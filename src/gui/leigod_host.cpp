// 雷神本地日志联动后台线程实现。
#include "gui/leigod_host.h"

#include <windows.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include <winhttp.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cwctype>
#include <filesystem>
#include <fstream>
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

constexpr int kPollMs = 500;
constexpr int kPathScanMs = 5000;
constexpr int kInitialTailBytes = 512 * 1024;
constexpr int kMaxReadBytes = 2 * 1024 * 1024;
constexpr int kGameExitGraceMs = 5000;
constexpr int kLaunchRetryMs = 2000;

std::wstring wide_from_utf8(const std::string& text) {
  if (text.empty()) return {};
  const int length = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                        nullptr, 0);
  if (length <= 0) return {};
  std::wstring result(static_cast<size_t>(length), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), length);
  return result;
}

std::string lower(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return value;
}

std::wstring trim_quotes(std::wstring value) {
  while (!value.empty() && (value.front() == L' ' || value.front() == L'\t')) value.erase(0, 1);
  while (!value.empty() && (value.back() == L' ' || value.back() == L'\t')) value.pop_back();
  if (value.size() >= 2 && value.front() == L'"' && value.back() == L'"') {
    value = value.substr(1, value.size() - 2);
  }
  return value;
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

std::wstring find_process_image(const wchar_t* expected_name) {
  HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snapshot == INVALID_HANDLE_VALUE) return {};
  PROCESSENTRY32W entry{};
  entry.dwSize = sizeof(entry);
  std::wstring result;
  if (Process32FirstW(snapshot, &entry)) {
    do {
      if (_wcsicmp(entry.szExeFile, expected_name) == 0) {
        result = process_image_path(entry.th32ProcessID);
        if (!result.empty()) break;
      }
    } while (Process32NextW(snapshot, &entry));
  }
  CloseHandle(snapshot);
  return result;
}

std::wstring leigod_install_dir() {
  const std::wstring image = find_process_image(L"leigod.exe");
  if (!image.empty()) return std::filesystem::path(image).parent_path().wstring();
  for (const wchar_t* guess : {L"C:\\Program Files\\LeiGod_Acc\\LeiGod_Acc",
                               L"C:\\Program Files (x86)\\LeiGod_Acc\\LeiGod_Acc"}) {
    if (std::filesystem::is_directory(guess)) return guess;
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
    if (std::filesystem::is_regular_file(candidate)) return candidate;
  }
  return {};
}

bool read_new_lines(const std::filesystem::path& path, uint64_t& offset, std::string& pending,
                    bool& initialized, leigod_automation::Parser& parser) {
  std::error_code error;
  const uint64_t size = std::filesystem::file_size(path, error);
  if (error) return false;
  if (!initialized || size < offset) {
    offset = size > static_cast<uint64_t>(kInitialTailBytes)
                 ? size - static_cast<uint64_t>(kInitialTailBytes)
                 : 0;
    pending.clear();
    initialized = true;
  }
  if (size == offset) return true;
  std::ifstream input(path, std::ios::binary);
  if (!input) return false;
  input.seekg(static_cast<std::streamoff>(offset));
  std::string chunk;
  chunk.resize(static_cast<size_t>(std::min<uint64_t>(size - offset, kMaxReadBytes)));
  input.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
  const std::streamsize got = input.gcount();
  if (got <= 0) return false;
  offset += static_cast<uint64_t>(got);
  std::string text = pending + chunk.substr(0, static_cast<size_t>(got));
  size_t start = 0;
  for (;;) {
    const size_t end = text.find('\n', start);
    if (end == std::string::npos) {
      pending = text.substr(start);
      break;
    }
    std::string line = text.substr(start, end - start);
    if (!line.empty() && line.back() == '\r') line.pop_back();
    parser.parse_line(line);
    start = end + 1;
  }
  return true;
}

bool process_exists(const std::vector<std::string>& names) {
  if (names.empty()) return false;
  std::vector<std::string> expected;
  expected.reserve(names.size());
  for (const auto& name : names) expected.push_back(lower(name));
  HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snapshot == INVALID_HANDLE_VALUE) return false;
  PROCESSENTRY32W entry{};
  entry.dwSize = sizeof(entry);
  bool found = false;
  if (Process32FirstW(snapshot, &entry)) {
    do {
      char name[512] = {0};
      const int length = WideCharToMultiByte(CP_UTF8, 0, entry.szExeFile, -1, name,
                                             static_cast<int>(sizeof(name)), nullptr, nullptr);
      if (length <= 0) continue;
      const std::string actual = lower(name);
      if (std::find(expected.begin(), expected.end(), actual) != expected.end()) {
        found = true;
        break;
      }
    } while (Process32NextW(snapshot, &entry));
  }
  CloseHandle(snapshot);
  return found;
}

bool launch_game(const std::string& launch_path) {
  const std::wstring command = wide_from_utf8(launch_path);
  if (command.empty()) return false;
  const std::wstring lower_command = [&] {
    std::wstring value = command;
    std::transform(value.begin(), value.end(), value.begin(),
                   [](wchar_t c) { return static_cast<wchar_t>(towlower(c)); });
    return value;
  }();
  const auto result = [&]() -> HINSTANCE {
    if (lower_command.find(L"://") != std::wstring::npos) {
      return ShellExecuteW(nullptr, L"open", command.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
    const size_t exe = lower_command.find(L".exe");
    if (exe == std::wstring::npos) {
      return ShellExecuteW(nullptr, L"open", command.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
    const std::wstring file = trim_quotes(command.substr(0, exe + 4));
    std::wstring arguments = command.substr(exe + 4);
    while (!arguments.empty() && (arguments.front() == L' ' || arguments.front() == L'\t')) {
      arguments.erase(0, 1);
    }
    const std::wstring directory = std::filesystem::path(file).parent_path().wstring();
    return ShellExecuteW(nullptr, L"open", file.c_str(),
                         arguments.empty() ? nullptr : arguments.c_str(),
                         directory.empty() ? nullptr : directory.c_str(), SW_SHOWNORMAL);
  }();
  return reinterpret_cast<INT_PTR>(result) > 32;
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

bool stop_acceleration(const std::wstring& install_dir, const std::string& game_id) {
  int game = 0;
  try {
    size_t consumed = 0;
    game = std::stoi(game_id, &consumed);
    if (consumed != game_id.size()) return false;
  } catch (...) {
    return false;
  }
  std::wstring url;
  if (!read_ws_url(install_dir, url)) return false;

  URL_COMPONENTS components{};
  components.dwStructSize = sizeof(components);
  wchar_t host[256] = {0};
  wchar_t path[2048] = {0};
  components.lpszHostName = host;
  components.dwHostNameLength = static_cast<DWORD>(sizeof(host) / sizeof(host[0]));
  components.lpszUrlPath = path;
  components.dwUrlPathLength = static_cast<DWORD>(sizeof(path) / sizeof(path[0]));
  std::wstring crack_url = url;
  if (crack_url.compare(0, 5, L"ws://") == 0) {
    crack_url.replace(0, 5, L"http://");
  } else if (crack_url.compare(0, 6, L"wss://") == 0) {
    crack_url.replace(0, 6, L"https://");
  }
  if (!WinHttpCrackUrl(crack_url.c_str(), 0, 0, &components)) return false;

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
  HINTERNET request = WinHttpOpenRequest(connect, L"GET", path, nullptr, WINHTTP_NO_REFERER,
                                         WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
  if (!request) {
    WinHttpCloseHandle(connect);
    WinHttpCloseHandle(session);
    return false;
  }
  if (!WinHttpSetOption(request, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0) ||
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
  bool ok = send_json(R"({"method":100020,"param":{},"id":1})") && receive_one();
  ok = ok && send_json(R"({"method":100033,"param":{},"id":1})") && receive_one();
  const std::string stop = std::string(R"({"method":100007,"param":{"game_id":)") +
                            std::to_string(game) +
                            R"(,"_reason":"other","reason":{"code":555,"message":"other"}},"id":1})";
  ok = ok && send_json(stop) && receive_one();
  WinHttpWebSocketClose(websocket, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, nullptr, 0);
  WinHttpCloseHandle(websocket);
  WinHttpCloseHandle(connect);
  WinHttpCloseHandle(session);
  return ok;
}

void worker_main() {
  leigod_automation::Parser parser;
  std::filesystem::path log_path;
  std::wstring install_dir;
  uint64_t offset = 0;
  std::string pending;
  bool initialized = false;
  bool launch_attempted = false;
  int launch_attempts = 0;
  int64_t last_launch_ms = 0;
  bool game_seen = false;
  int64_t game_missing_since_ms = 0;
  std::string handled_game_id;
  bool stop_sent = false;
  int64_t last_path_scan_ms = 0;

  for (;;) {
    {
      std::unique_lock<std::mutex> lock(g_mutex);
      if (g_cv.wait_for(lock, std::chrono::milliseconds(kPollMs), [] { return g_stop; })) return;
    }

    const int64_t now = GetTickCount64();
    if (install_dir.empty() || now - last_path_scan_ms >= kPathScanMs) {
      last_path_scan_ms = now;
      install_dir = leigod_install_dir();
      const auto next_path = today_log(install_dir);
      if (next_path != log_path) {
        log_path = next_path;
        offset = 0;
        pending.clear();
        initialized = false;
        parser = leigod_automation::Parser{};
      }
    }
    if (log_path.empty()) continue;
    read_new_lines(log_path, offset, pending, initialized, parser);
    const auto& state = parser.state();
    if (!state.accelerating) {
      handled_game_id.clear();
      launch_attempted = false;
      launch_attempts = 0;
      game_seen = false;
      game_missing_since_ms = 0;
      stop_sent = false;
      continue;
    }
    if (state.game_id.empty() || (handled_game_id == state.game_id && stop_sent)) continue;
    if (handled_game_id != state.game_id) {
      handled_game_id = state.game_id;
      launch_attempted = false;
      launch_attempts = 0;
      game_seen = false;
      game_missing_since_ms = 0;
      stop_sent = false;
    }
    if (!launch_attempted && !state.launch_path.empty() &&
        (launch_attempts == 0 || now - last_launch_ms >= kLaunchRetryMs)) {
      ++launch_attempts;
      last_launch_ms = now;
      launch_attempted = launch_game(state.launch_path);
      debug_log::append(L"leigod.log",
                        std::string("launch game_id=") + state.game_id +
                            (launch_attempted ? " ok path=" : " failed path=") + state.launch_path);
    }
    if (!launch_attempted || stop_sent) continue;
    const bool alive = process_exists(state.game_processes);
    if (alive) {
      game_seen = true;
      game_missing_since_ms = 0;
      continue;
    }
    if (!game_seen) continue;
    if (game_missing_since_ms == 0) game_missing_since_ms = now;
    if (now - game_missing_since_ms < kGameExitGraceMs) continue;
    stop_sent = stop_acceleration(install_dir, state.game_id);
    debug_log::append(L"leigod.log",
                      std::string("stop acceleration game_id=") + state.game_id +
                          (stop_sent ? " ok" : " failed"));
  }
}

}  // namespace

void start() {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (g_worker.joinable()) return;
  g_stop = false;
  g_worker = std::thread(worker_main);
  debug_log::append(L"leigod.log", "watcher started");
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
  g_stop = false;
  debug_log::append(L"leigod.log", "watcher stopped");
}

}  // namespace gui::leigod_host
