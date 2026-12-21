// 雷神本地日志联动后台线程实现。
#include "gui/leigod_host.h"

#include <windows.h>
#include <tlhelp32.h>
#include <winhttp.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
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
bool g_pending_success = false;
uint64_t g_event_ready_at = 0;
uint64_t g_last_poll_ms = 0;
uint64_t g_generation = 0;
uint64_t g_last_stopped_session = 0;
uint64_t g_stop_inflight = 0;
std::wstring g_install_dir;

constexpr int kPollMs = 500;
constexpr int kPathScanMs = 5000;
constexpr int kInitialTailBytes = 512 * 1024;
constexpr int kMaxReadBytes = 2 * 1024 * 1024;
constexpr int kGameExitGraceMs = 5000;
constexpr int kMetadataGraceMs = 1500;
constexpr int kMaxSessionAgeMs = 2500;
constexpr int kStopConfirmationMs = 10000;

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

std::wstring leigod_install_dir(DWORD& process_id) {
  process_id = 0;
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

std::filesystem::path today_log(const std::wstring& install_dir) {
  if (install_dir.empty()) return {};
  SYSTEMTIME now{};
  GetLocalTime(&now);
  const std::wstring name = L"main-" + std::to_wstring(now.wYear) + L"-" +
                            std::to_wstring(now.wMonth) + L"-" + std::to_wstring(now.wDay) + L".log";
  for (const auto& directory : {std::filesystem::path(install_dir) / L"resources" / L"llogs",
                                std::filesystem::path(install_dir) / L"llogs"}) {
    const auto candidate = directory / name;
    std::error_code error;
    if (std::filesystem::is_regular_file(candidate, error)) return candidate;
  }
  return {};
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
  // 初次仅重放文件尾部建立基准，永远不发布旧 running 边沿。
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
      parser.parse_line(line, historical);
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

bool current_unlocked(const SessionContext& session) {
  return !g_stop && g_session && g_last_poll_ms != 0 &&
         GetTickCount64() - g_last_poll_ms <= kMaxSessionAgeMs &&
         leigod_automation::same_session(*g_session, session);
}

bool read_ws_url(const std::wstring& install_dir, std::wstring& url) {
  std::vector<std::filesystem::path> candidates = {
      std::filesystem::path(install_dir) / L"resources" / L"leishenSdk" / L"baseurl.json",
      std::filesystem::path(install_dir) / L"resources" / L"leishensdk" / L"baseurl.json",
      std::filesystem::path(install_dir) / L"baseurl.json",
  };
  const std::wstring sdk_image = find_process_image(L"leishensdk.exe");
  if (!sdk_image.empty()) {
    candidates.push_back(std::filesystem::path(sdk_image).parent_path() / L"baseurl.json");
  }
  for (const auto& path : candidates) {
    std::ifstream input(path, std::ios::binary);
    if (!input) continue;
    const std::string text((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    const size_t key = text.find("\"ws_url\"");
    if (key == std::string::npos) continue;
    const size_t colon = text.find(':', key);
    const size_t first = text.find('"', colon == std::string::npos ? key : colon + 1);
    const size_t last = first == std::string::npos ? std::string::npos : text.find('"', first + 1);
    if (first == std::string::npos || last == std::string::npos) continue;
    url = wide_from_utf8(text.substr(first + 1, last - first - 1));
    if (!url.empty()) return true;
  }
  return false;
}

bool stop_acceleration(const std::wstring& install_dir, const std::string& game_id,
                       const std::function<bool()>& still_current) {
  int game = 0;
  try {
    size_t consumed = 0;
    game = std::stoi(game_id, &consumed);
    if (consumed != game_id.size() || game <= 0) return false;
  } catch (...) {
    return false;
  }
  std::wstring url;
  if (!read_ws_url(install_dir, url)) return false;

  URL_COMPONENTS components{};
  components.dwStructSize = sizeof(components);
  wchar_t host[256] = {0};
  wchar_t path[2048] = {0};
  wchar_t extra[2048] = {0};
  components.lpszHostName = host;
  components.dwHostNameLength = static_cast<DWORD>(sizeof(host) / sizeof(host[0]));
  components.lpszUrlPath = path;
  components.dwUrlPathLength = static_cast<DWORD>(sizeof(path) / sizeof(path[0]));
  components.lpszExtraInfo = extra;
  components.dwExtraInfoLength = static_cast<DWORD>(sizeof(extra) / sizeof(extra[0]));
  std::wstring crack_url = url;
  if (crack_url.compare(0, 5, L"ws://") == 0) {
    crack_url.replace(0, 5, L"http://");
  } else if (crack_url.compare(0, 6, L"wss://") == 0) {
    crack_url.replace(0, 6, L"https://");
  } else return false;
  if (!WinHttpCrackUrl(crack_url.c_str(), 0, 0, &components)) return false;
  // baseurl.json 是本地 SDK 配置，只允许连接本机已知的 SDK 地址。
  if (_wcsicmp(host, L"localhost") != 0 && _wcsicmp(host, L"127.0.0.1") != 0 &&
      _wcsicmp(host, L"[::1]") != 0 && _wcsicmp(host, L"::1") != 0) return false;
  if (!still_current()) return false;

  HINTERNET session = WinHttpOpen(L"dormouse-leigod/" DORMOUSE_VERSION,
                                  WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME,
                                  WINHTTP_NO_PROXY_BYPASS, 0);
  if (!session) return false;
  WinHttpSetTimeouts(session, 3000, 3000, 5000, 5000);
  HINTERNET connect = WinHttpConnect(session, host, components.nPort, 0);
  if (!connect) {
    WinHttpCloseHandle(session);
    return false;
  }
  const bool secure = url.size() >= 6 &&
                      (url.compare(0, 6, L"wss://") == 0 ||
                       components.nScheme == INTERNET_SCHEME_HTTPS);
  const DWORD flags = secure ? WINHTTP_FLAG_SECURE : 0;
  const std::wstring request_path = std::wstring(path[0] ? path : L"/") + extra;
  HINTERNET request = WinHttpOpenRequest(connect, L"GET", request_path.c_str(), nullptr, WINHTTP_NO_REFERER,
                                         WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
  if (!request) {
    WinHttpCloseHandle(connect);
    WinHttpCloseHandle(session);
    return false;
  }
  DWORD redirect_policy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
  if (!WinHttpSetOption(request, WINHTTP_OPTION_REDIRECT_POLICY, &redirect_policy, sizeof(redirect_policy)) ||
      !WinHttpSetOption(request, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0) ||
      !WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0,
                          0, 0) ||
      !WinHttpReceiveResponse(request, nullptr)) {
    WinHttpCloseHandle(request);
    WinHttpCloseHandle(connect);
    WinHttpCloseHandle(session);
    return false;
  }
  HINTERNET websocket = WinHttpWebSocketCompleteUpgrade(request, 0);
  WinHttpCloseHandle(request);
  if (!websocket) {
    WinHttpCloseHandle(connect);
    WinHttpCloseHandle(session);
    return false;
  }

  const auto send_json = [&](const std::string& text) {
    return WinHttpWebSocketSend(websocket, WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
                                const_cast<char*>(text.data()),
                                static_cast<DWORD>(text.size())) == ERROR_SUCCESS;
  };
  char receive_buffer[2048] = {0};
  DWORD received = 0;
  WINHTTP_WEB_SOCKET_BUFFER_TYPE buffer_type = WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE;
  const auto receive_one = [&] {
    received = 0;
    return WinHttpWebSocketReceive(websocket, receive_buffer, sizeof(receive_buffer) - 1, &received,
                                   &buffer_type) == ERROR_SUCCESS;
  };
  bool ok = still_current() && send_json(R"({"method":100020,"param":{},"id":1})") && receive_one();
  ok = ok && still_current() && send_json(R"({"method":100033,"param":{},"id":1})") && receive_one();
  const std::string stop = std::string(R"({"method":100007,"param":{"game_id":)") +
                            std::to_string(game) +
                            R"(,"_reason":"other","reason":{"code":555,"message":"other"}},"id":1})";
  // 握手可能耗时，会话可能在此期间改变。发出 100007 前重新确认会话。
  // SDK 的响应格式未记录，发送成功仅代表已提交请求，最终结果由同一会话 normal 日志确认。
  ok = ok && still_current() && send_json(stop);
  if (ok) (void)receive_one();
  WinHttpWebSocketClose(websocket, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, nullptr, 0);
  WinHttpCloseHandle(websocket);
  WinHttpCloseHandle(connect);
  WinHttpCloseHandle(session);
  return ok;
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
  DWORD client_pid = 0;
  LogTail tail;
  uint64_t last_path_scan_ms = 0;

  for (;;) {
    {
      std::unique_lock<std::mutex> lock(g_mutex);
      if (g_cv.wait_for(lock, std::chrono::milliseconds(kPollMs), [] { return g_stop; })) return;
    }

    const uint64_t now = GetTickCount64();
    if (last_path_scan_ms == 0 || now - last_path_scan_ms >= (log_path.empty() ? kPollMs : kPathScanMs)) {
      last_path_scan_ms = now;
      DWORD next_pid = 0;
      install_dir = leigod_install_dir(next_pid);
      const auto next_path = today_log(install_dir);
      if (next_path != log_path || next_pid != client_pid) {
        const bool path_changed = next_path != log_path;
        client_pid = next_pid;
        log_path = next_path;
        if (path_changed) tail = {};
        parser.reset();
      }
    }
    const auto result = log_path.empty() ? ReadResult::Failed : read_new_lines(log_path, tail, parser, started_at);
    // 文件暂时被锁定时保留偏移，下次从原位置继续读。会话对外暂时失效，不能发停止请求。
    std::lock_guard<std::mutex> lock(g_mutex);
    g_generation = parser.generation();
    g_last_stopped_session = parser.last_stopped_session_id();
    if (result != ReadResult::CaughtUp) {
      g_last_poll_ms = 0;
      // 保留尚未消费的成功事件，短暂读取失败只让会话暂时不可用。
      continue;
    }
    const auto next_session = parser.current_session();
    if (!g_session || !next_session || !leigod_automation::same_session(*g_session, *next_session)) {
      g_pending_success = false;
    }
    g_session = next_session;
    g_install_dir = install_dir;
    g_last_poll_ms = GetTickCount64();
    if (parser.take_acceleration_success()) {
      g_pending_success = true;
      g_event_ready_at = g_last_poll_ms + kMetadataGraceMs;
    }
  }
}

using automation_pipeline::NodeOutcome;

NodeOutcome wait_game_exit(const std::optional<SessionContext>& session,
                           const program_store::ProgramProfile* profile,
                           int timeout_ms, const std::atomic<bool>& abort) {
  std::vector<std::string> names;
  if (profile) {
    const auto process = profile_process(*profile);
    if (!process.empty()) names.push_back(process);
  }
  leigod_automation::ExitObservation observation;
  const uint64_t started = GetTickCount64();
  for (;;) {
    if (abort.load()) return {false, "执行已中断"};
    if (session) {
      const auto current = current_session();
      if (!current || !leigod_automation::same_session(*session, *current)) {
        return {false, "雷神加速会话已改变"};
      }
      if ((!profile || profile->process_name.empty()) && !current->game_processes.empty() &&
          names != current->game_processes) {
        names = current->game_processes;
        // 迟到的游戏进程信息可能把启动器换成真正的游戏进程，需要重新观察目标运行。
        observation = {};
      }
    }
    if (names.empty()) return {false, "缺少游戏进程信息，请配置目标软件的进程名"};
    const auto alive = process_exists(names);
    const uint64_t now = GetTickCount64();
    if (observation.observe(alive, now, session ? kGameExitGraceMs : 0)) {
      return {true, "已确认游戏进程退出"};
    }
    if (timeout_ms > 0 && now - started >= static_cast<uint64_t>(timeout_ms)) {
      return {false, "等待游戏退出超时"};
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
  }
}

struct StopClaim {
  uint64_t session_id;
  ~StopClaim() {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_stop_inflight == session_id) g_stop_inflight = 0;
  }
};

NodeOutcome stop_session(const SessionContext& session, const std::atomic<bool>& abort) {
  if (session.session_id == 0 || session.game_id.empty()) return {false, "缺少有效的雷神会话"};
  std::wstring install_dir;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_last_stopped_session == session.session_id) return {true, "雷神已停止本次加速"};
    if (!current_unlocked(session)) return {false, "雷神加速会话已改变"};
    if (g_stop_inflight != 0) return {false, "已有雷神关闭加速请求正在执行"};
    g_stop_inflight = session.session_id;
    install_dir = g_install_dir;
  }
  StopClaim claim{session.session_id};
  const bool sent = stop_acceleration(install_dir, session.game_id, [&] {
    return !abort.load() && is_current_session(session);
  });
  if (!sent) return {false, "雷神本地 SDK 关闭请求发送失败或会话已改变"};
  const uint64_t started = GetTickCount64();
  for (;;) {
    if (abort.load()) return {false, "执行已中断"};
    {
      std::lock_guard<std::mutex> lock(g_mutex);
      if (g_last_stopped_session == session.session_id) {
        debug_log::append(L"leigod.log", "confirmed stop game_id=" + session.game_id);
        return {true, "已确认雷神停止本次加速"};
      }
      if (g_stop || g_generation != session.session_id) return {false, "雷神加速会话已改变"};
    }
    if (GetTickCount64() - started >= kStopConfirmationMs) {
      return {false, "已发送关闭加速请求，但未收到本次会话停止确认"};
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
  }
}

}  // namespace

void start() {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (g_worker.joinable()) return;
  g_stop = false;
  g_pending_success = false;
  g_session.reset();
  g_worker = std::thread(worker_main);
  debug_log::append(L"leigod.log", "watcher started");
}

std::optional<SessionContext> take_acceleration_success() {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (!g_pending_success || !g_session || !current_unlocked(*g_session)) return std::nullopt;
  if (g_session->game_processes.empty() && GetTickCount64() < g_event_ready_at) return std::nullopt;
  g_pending_success = false;
  return g_session;
}

std::optional<SessionContext> current_session() {
  std::lock_guard<std::mutex> lock(g_mutex);
  return g_session && current_unlocked(*g_session) ? g_session : std::nullopt;
}

bool is_current_session(const SessionContext& session) {
  std::lock_guard<std::mutex> lock(g_mutex);
  return current_unlocked(session);
}

pipeline_host::LeigodAdapter make_adapter(std::optional<SessionContext> session,
                                          std::string trigger_program_id) {
  return [session = std::move(session), target_id = std::move(trigger_program_id)](
                                          const automation_pipeline::Node& node,
                                          const program_store::Store& programs,
                                          std::optional<program_runner::Result>& program,
                                          const std::atomic<bool>& abort) mutable -> NodeOutcome {
    using automation_pipeline::NodeKind;
    if (abort.load()) return {false, "执行已中断"};
    if (node.kind == NodeKind::WaitGameExit) {
      const auto* profile = find_profile(programs, target_id);
      if (!target_id.empty() && !profile) return {false, "目标软件未启用或不存在"};
      if (!session && !profile) return {false, "缺少等待退出的目标软件"};
      return wait_game_exit(session, profile, node.value, abort);
    }
    if (!session) return {false, "此雷神节点需要实时加速会话"};
    if (node.kind == NodeKind::StopLeigod) {
      if (!target_id.empty() && !find_profile(programs, target_id)) {
        return {false, "目标软件未启用或不存在"};
      }
      return stop_session(*session, abort);
    }
    if (node.kind != NodeKind::StartGame) return {false, "不支持的雷神节点"};
    if (!is_current_session(*session)) return {false, "雷神加速会话已改变"};
    const auto* profile = find_profile(programs, node.program_id);
    if (!profile || profile->executable_path.empty()) return {false, "目标游戏未启用或不存在"};
    // 日志中的 launch_path 仅用于诊断，不作为可执行命令。启动参数完全来自用户保存的配置。
    program_control::WindowsProcessApi api;
    if (!api.find_matching(*profile).empty()) {
      target_id = profile->id;
      return {true, "目标游戏已运行"};
    }
    if (abort.load() || !is_current_session(*session)) return {false, "执行已中断或雷神会话已改变"};
    const auto result = api.launch(*profile);
    program.emplace();
    program->kind = program_runner::Kind::Start;
    program->program_id = profile->id;
    program->launch = result;
    if (result.ok) target_id = profile->id;
    return {result.ok, result.message};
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
  g_pending_success = false;
  g_stop = false;
  debug_log::append(L"leigod.log", "watcher stopped");
}

}  // namespace gui::leigod_host
