// 雷神本地日志联动后台线程实现。
#include "gui/leigod_host.h"

#include <windows.h>
#include <tlhelp32.h>
#include <winhttp.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "leigod_automation_math.h"
#include "gui/debug_log.h"
#include "version.h"

namespace gui::leigod_host {
namespace {

std::mutex g_mutex;
std::condition_variable g_cv;
std::thread g_worker;
bool g_stop = false;
std::optional<SessionContext> g_session;
uint64_t g_last_poll_ms = 0;
uint64_t g_generation = 0;
uint64_t g_last_stopped_session = 0;
std::wstring g_install_dir;

constexpr int kPollMs = 500;
constexpr int kPathScanMs = 5000;
constexpr int kInitialTailBytes = 512 * 1024;
constexpr int kMaxReadBytes = 2 * 1024 * 1024;
constexpr int kGameExitGraceMs = 5000;

std::wstring wide_from_utf8(const std::string& text) {
  if (text.empty()) return {};
  const int length = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                        nullptr, 0);
  if (length <= 0) return {};
  std::wstring result(static_cast<size_t>(length), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), length);
  return result;
}

std::wstring process_image_path(DWORD pid) {
  HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (!process) return {};
  std::wstring result(32768, L'\0');
  DWORD length = static_cast<DWORD>(result.size());
  const bool ok = QueryFullProcessImageNameW(process, 0, result.data(), &length) != FALSE;
  CloseHandle(process);
  if (!ok) return {};
  result.resize(length);
  return result;
}

std::wstring find_process_image(const wchar_t* expected_name, DWORD* process_id = nullptr) {
  HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snapshot == INVALID_HANDLE_VALUE) return {};
  PROCESSENTRY32W entry{};
  entry.dwSize = sizeof(entry);
  std::wstring result;
  if (Process32FirstW(snapshot, &entry)) {
    do {
      if (_wcsicmp(entry.szExeFile, expected_name) == 0) {
        if (process_id) *process_id = entry.th32ProcessID;
        result = process_image_path(entry.th32ProcessID);
        if (!result.empty()) break;
      }
    } while (Process32NextW(snapshot, &entry));
  }
  CloseHandle(snapshot);
  return result;
}

std::wstring leigod_install_dir() {
  DWORD process_id = 0;
  const std::wstring image = find_process_image(L"leigod.exe", &process_id);
  if (!image.empty()) return std::filesystem::path(image).parent_path().wstring();
  if (process_id == 0) return {};
  for (const wchar_t* guess : {L"C:\\Program Files\\LeiGod_Acc\\LeiGod_Acc",
                                L"C:\\Program Files (x86)\\LeiGod_Acc\\LeiGod_Acc"}) {
    std::error_code error;
    if (std::filesystem::is_directory(guess, error)) return guess;
  }
  return {};
}

std::filesystem::path latest_main_log(const std::wstring& install_dir) {
  if (install_dir.empty()) return {};
  std::filesystem::path best;
  std::filesystem::file_time_type best_time{};
  bool found = false;
  for (const auto& directory : {std::filesystem::path(install_dir) / L"resources" / L"llogs",
                                std::filesystem::path(install_dir) / L"llogs"}) {
    const auto candidate = leigod_automation::latest_main_log_in(directory);
    if (candidate.empty()) continue;
    std::error_code error;
    const auto modified = std::filesystem::last_write_time(candidate, error);
    if (error) continue;
    if (!found || modified > best_time) {
      best = candidate;
      best_time = modified;
      found = true;
    }
  }
  return best;
}

std::filesystem::path latest_http_log(const std::wstring& install_dir) {
  if (install_dir.empty()) return {};
  std::filesystem::path best;
  std::filesystem::file_time_type best_time{};
  bool found = false;
  for (const auto& directory : {std::filesystem::path(install_dir) / L"resources" / L"llogs",
                                std::filesystem::path(install_dir) / L"llogs"}) {
    const auto candidate = leigod_automation::latest_http_log_in(directory);
    if (candidate.empty()) continue;
    std::error_code error;
    const auto modified = std::filesystem::last_write_time(candidate, error);
    if (error) continue;
    if (!found || modified > best_time) {
      best = candidate;
      best_time = modified;
      found = true;
    }
  }
  return best;
}

// 暂停时长接口需要客户端当前登录令牌。雷神客户端会把请求 URL 写进 http-*.log，
// 令牌只在本机读取并直接提交给雷神官方接口，不写进任何诊断日志。
std::string read_account_token(const std::wstring& install_dir) {
  const auto path = latest_http_log(install_dir);
  if (path.empty()) return {};
  std::ifstream input(path, std::ios::binary);
  if (!input) return {};
  const std::string text((std::istreambuf_iterator<char>(input)),
                         std::istreambuf_iterator<char>());
  return leigod_automation::extract_account_token(text);
}

struct HandleCloser {
  void operator()(HANDLE handle) const { if (handle && handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
};
using ScopedHandle = std::unique_ptr<void, HandleCloser>;

struct LogTail {
  uint64_t offset = 0;
  std::string pending;
  bool initialized = false;
  bool discard_partial = false;
  DWORD volume = 0;
  uint64_t file_index = 0;
};

enum class ReadResult { Failed, Behind, CaughtUp };

ReadResult read_new_lines(const std::filesystem::path& path, LogTail& tail,
                          leigod_automation::Parser& parser, uint64_t started_at) {
  ScopedHandle input(CreateFileW(path.c_str(), GENERIC_READ,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                 nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
  if (input.get() == INVALID_HANDLE_VALUE) return ReadResult::Failed;
  BY_HANDLE_FILE_INFORMATION info{};
  if (!GetFileInformationByHandle(input.get(), &info)) return ReadResult::Failed;
  const uint64_t size = (static_cast<uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
  const uint64_t index = (static_cast<uint64_t>(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
  const bool new_source = !tail.initialized || size < tail.offset ||
      tail.volume != info.dwVolumeSerialNumber || tail.file_index != index;
  const uint64_t created_at = (static_cast<uint64_t>(info.ftCreationTime.dwHighDateTime) << 32) |
                              info.ftCreationTime.dwLowDateTime;
  // 本次监视开始后新创建的日志（含跨日轮转）是实时事件，不能全当历史吞掉。
  const bool historical = new_source && created_at < started_at;
  if (new_source) {
    parser.reset();
    tail = {};
    tail.offset = historical && size > kInitialTailBytes ? size - kInitialTailBytes : 0;
    tail.initialized = true;
    tail.discard_partial = tail.offset != 0;
    tail.volume = info.dwVolumeSerialNumber;
    tail.file_index = index;
  }
  if (size == tail.offset) return ReadResult::CaughtUp;
  LARGE_INTEGER position{};
  position.QuadPart = static_cast<LONGLONG>(tail.offset);
  if (!SetFilePointerEx(input.get(), position, nullptr, FILE_BEGIN)) return ReadResult::Failed;
  // 初次仅重放文件尾部，建立当前加速会话的基线。
  const DWORD wanted = static_cast<DWORD>(std::min<uint64_t>(size - tail.offset, kMaxReadBytes));
  std::string chunk(wanted, '\0');
  DWORD got = 0;
  if (!ReadFile(input.get(), chunk.data(), wanted, &got, nullptr) || got != wanted) return ReadResult::Failed;
  tail.offset += got;
  const std::string text = tail.pending + chunk;
  size_t start = 0;
  for (;;) {
    const size_t end = text.find('\n', start);
    if (end == std::string::npos) {
      tail.pending = text.substr(start);
      break;
    }
    if (tail.discard_partial) {
      tail.discard_partial = false;
    } else {
      std::string line = text.substr(start, end - start);
      if (!line.empty() && line.back() == '\r') line.pop_back();
      parser.parse_line(line);
    }
    start = end + 1;
  }
  if (historical && !tail.pending.empty()) {
    // 启动时已存在但未写完的日志行仍属于历史，不在下一拍补发事件。
    tail.pending.clear();
    tail.discard_partial = true;
  }
  return tail.offset == size ? ReadResult::CaughtUp : ReadResult::Behind;
}

std::optional<bool> process_exists(const std::vector<std::string>& names) {
  if (names.empty()) return std::nullopt;
  std::vector<std::wstring> expected;
  for (const auto& name : names) expected.push_back(wide_from_utf8(name));
  ScopedHandle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
  if (snapshot.get() == INVALID_HANDLE_VALUE) return std::nullopt;
  PROCESSENTRY32W entry{};
  entry.dwSize = sizeof(entry);
  if (!Process32FirstW(snapshot.get(), &entry)) return std::nullopt;
  do {
    for (const auto& name : expected) {
      if (_wcsicmp(entry.szExeFile, name.c_str()) == 0) return true;
    }
  } while (Process32NextW(snapshot.get(), &entry));
  if (GetLastError() != ERROR_NO_MORE_FILES) return std::nullopt;
  return false;
}

const program_store::ProgramProfile* find_profile(const program_store::Store& programs,
                                                   const std::string& id) {
  for (const auto& profile : programs.profiles) {
    if (profile.id == id && profile.enabled) return &profile;
  }
  return nullptr;
}

std::string profile_process(const program_store::ProgramProfile& profile) {
  return profile.process_name.empty() ? std::filesystem::path(profile.executable_path).filename().u8string()
                                      : profile.process_name;
}

std::wstring install_directory() {
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_install_dir.empty()) return g_install_dir;
  }
  return leigod_install_dir();
}

bool https_post_json(const wchar_t* host, const wchar_t* path, const std::string& body,
                     std::string& response) {
  response.clear();
  HINTERNET session = WinHttpOpen(L"dormouse-leigod/" DORMOUSE_VERSION,
                                  WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                                  WINHTTP_NO_PROXY_BYPASS, 0);
  if (!session) return false;
  WinHttpSetTimeouts(session, 5000, 5000, 8000, 8000);
  HINTERNET connect = WinHttpConnect(session, host, INTERNET_DEFAULT_HTTPS_PORT, 0);
  if (!connect) {
    WinHttpCloseHandle(session);
    return false;
  }
  HINTERNET request = WinHttpOpenRequest(connect, L"POST", path, nullptr, WINHTTP_NO_REFERER,
                                         WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
  if (!request) {
    WinHttpCloseHandle(connect);
    WinHttpCloseHandle(session);
    return false;
  }
  const std::wstring headers = L"Content-Type: application/json\r\nAccept: application/json\r\n";
  bool ok = WinHttpSendRequest(request, headers.c_str(), static_cast<DWORD>(headers.size()),
                               WINHTTP_NO_REQUEST_DATA, 0, static_cast<DWORD>(body.size()), 0) != FALSE;
  DWORD written = 0;
  if (ok && !body.empty()) {
    ok = WinHttpWriteData(request, body.data(), static_cast<DWORD>(body.size()), &written) != FALSE &&
         written == body.size();
  }
  ok = ok && WinHttpReceiveResponse(request, nullptr) != FALSE;
  DWORD status = 0;
  DWORD status_size = sizeof(status);
  if (ok) {
    ok = WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_size,
                             WINHTTP_NO_HEADER_INDEX) != FALSE &&
         status >= 200 && status < 300;
  }
  while (ok) {
    DWORD available = 0;
    if (!WinHttpQueryDataAvailable(request, &available)) {
      ok = false;
      break;
    }
    if (available == 0) break;
    if (available > 1024 * 1024 || response.size() + available > 1024 * 1024) {
      ok = false;
      break;
    }
    std::string chunk(available, '\0');
    DWORD got = 0;
    if (!WinHttpReadData(request, chunk.data(), available, &got) || got == 0) {
      ok = false;
      break;
    }
    response.append(chunk.data(), got);
  }
  WinHttpCloseHandle(request);
  WinHttpCloseHandle(connect);
  WinHttpCloseHandle(session);
  return ok;
}

int json_int_field(const nlohmann::json& object, const char* key, int fallback) {
  if (!object.is_object()) return fallback;
  const auto it = object.find(key);
  if (it == object.end() || !it->is_number_integer()) return fallback;
  return it->get<int>();
}

// 调用雷神官方账号暂停接口（与 leigod-guard 的 /api/user/pause 相同）。
// 已处于暂停状态时接口可能返回非 0，再查一次 user/info 的 pause_status_id 兜底。
bool pause_account_time(const std::wstring& install_dir, std::string& error) {
  const std::string token = read_account_token(install_dir);
  if (token.empty()) {
    error = "无法读取雷神账号登录状态，请先打开雷神客户端并确认已登录";
    return false;
  }
  const std::string body = nlohmann::json{{"account_token", token}, {"lang", "zh_CN"}}.dump();
  std::string response;
  if (!https_post_json(L"webapi.leigod.com", L"/api/user/pause", body, response)) {
    error = "雷神暂停时长请求失败，请检查网络";
    return false;
  }
  const auto parsed = nlohmann::json::parse(response, nullptr, false);
  if (json_int_field(parsed, "code", -1) == 0) return true;
  std::string info_response;
  if (https_post_json(L"webapi.leigod.com", L"/api/user/info", body, info_response)) {
    const auto info = nlohmann::json::parse(info_response, nullptr, false);
    if (json_int_field(info, "code", -1) == 0 && info.is_object() && info.contains("data") &&
        json_int_field(info["data"], "pause_status_id", 0) == 1) {
      return true;
    }
  }
  std::string message;
  if (parsed.is_object()) {
    const auto it = parsed.find("msg");
    if (it != parsed.end() && it->is_string()) message = it->get<std::string>();
  }
  error = message.empty() ? "雷神暂停时长失败" : "雷神暂停时长失败：" + message;
  return false;
}

void worker_main() {
  FILETIME started{};
  GetSystemTimeAsFileTime(&started);
  const uint64_t started_at = (static_cast<uint64_t>(started.dwHighDateTime) << 32) |
                              started.dwLowDateTime;
  uint64_t generation = 0;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    generation = g_generation;
  }
  leigod_automation::Parser parser(generation);
  std::filesystem::path log_path;
  std::wstring install_dir;
  LogTail tail;
  uint64_t last_path_scan_ms = 0;

  for (;;) {
    {
      std::unique_lock<std::mutex> lock(g_mutex);
      if (g_cv.wait_for(lock, std::chrono::milliseconds(kPollMs), [] { return g_stop; })) return;
    }

    const uint64_t now = GetTickCount64();
    bool source_changed = false;
    if (last_path_scan_ms == 0 || now - last_path_scan_ms >= (log_path.empty() ? kPollMs : kPathScanMs)) {
      last_path_scan_ms = now;
      install_dir = leigod_install_dir();
      const auto next_path = latest_main_log(install_dir);
      // 只认日志源变化，不按 leigod.exe 的 PID 重置：客户端有多个同名子进程，
      // 枚举顺序变化会误清空正在跟踪的加速会话。
      if (next_path != log_path) {
        log_path = next_path;
        tail = {};
        parser.reset();
        source_changed = true;
        debug_log::append(L"leigod.log",
                          "log source=" + (log_path.empty() ? std::string("none")
                                                             : log_path.u8string()));
      }
    }
    const auto result = log_path.empty() ? ReadResult::Failed : read_new_lines(log_path, tail, parser, started_at);
    // 文件暂时被锁定时保留偏移，下次从原位置继续读。会话对外暂时失效，不能发停止请求。
    std::lock_guard<std::mutex> lock(g_mutex);
    // 日志源变了（雷神关闭 / 跨日轮转）：旧会话立即作废，不能拿过期状态当成仍在加速。
    if (source_changed) {
      g_session.reset();
      g_last_poll_ms = 0;
    }
    g_generation = parser.generation();
    g_last_stopped_session = parser.last_stopped_session_id();
    if (result != ReadResult::CaughtUp) {
      g_last_poll_ms = 0;
      // 短暂读取失败只让会话暂时不可用，下次从原位置继续读。
      continue;
    }
    const auto next_session = parser.current_session();
    g_session = next_session;
    g_install_dir = install_dir;
    g_last_poll_ms = GetTickCount64();
  }
}

using automation_pipeline::NodeOutcome;

NodeOutcome wait_game_exit(const program_store::ProgramProfile& profile,
                           int timeout_ms, const std::atomic<bool>& abort) {
  const std::string name = profile_process(profile);
  if (name.empty()) return {false, "缺少软件进程信息，请在软件配置中填写进程名"};
  leigod_automation::ExitObservation observation;
  const uint64_t started = GetTickCount64();
  for (;;) {
    if (abort.load()) return {false, "执行已中断"};
    const auto alive = process_exists({name});
    const uint64_t now = GetTickCount64();
    if (observation.observe(alive, now, kGameExitGraceMs)) {
      return {true, "已确认软件进程退出"};
    }
    if (timeout_ms > 0 && now - started >= static_cast<uint64_t>(timeout_ms)) {
      return {false, "等待软件退出超时"};
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
  }
}

}  // namespace

void start() {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (g_worker.joinable()) return;
  g_stop = false;
  g_session.reset();
  g_worker = std::thread(worker_main);
  debug_log::append(L"leigod.log", "watcher started");
}

pipeline_host::LeigodAdapter make_adapter(std::string trigger_program_id) {
  return [target_id = std::move(trigger_program_id)](
                                          const automation_pipeline::Node& node,
                                          const program_store::Store& programs,
                                          std::optional<program_runner::Result>&,
                                          const std::atomic<bool>& abort) mutable -> NodeOutcome {
    using automation_pipeline::NodeKind;
    if (abort.load()) return {false, "执行已中断"};
    const auto* profile = find_profile(programs, target_id);
    if (!profile) return {false, "目标软件未启用或不存在"};
    if (node.kind == NodeKind::WaitGameExit) {
      return wait_game_exit(*profile, node.value, abort);
    }
    if (node.kind == NodeKind::StopLeigod || node.kind == NodeKind::PauseLeigod) {
      // Account billing is independent of acceleration sessions. Free services may
      // remain accelerated after pausing time, and the client UI may stay stale.
      // Never click client buttons or require a session-stop event for this action.
      std::string pause_error;
      if (!pause_account_time(install_directory(), pause_error)) {
        debug_log::append(L"leigod.log", "pause time failed: " + pause_error);
        return {false, pause_error};
      }
      debug_log::append(L"leigod.log", "account time paused");
      return {true, "已暂停雷神时长"};
    }
    return {false, "不支持的雷神节点"};
  };
}

void stop() {
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_worker.joinable()) return;
    g_stop = true;
  }
  g_cv.notify_all();
  g_worker.join();
  std::lock_guard<std::mutex> lock(g_mutex);
  g_session.reset();
  g_stop = false;
  debug_log::append(L"leigod.log", "watcher stopped");
}

}  // namespace gui::leigod_host
