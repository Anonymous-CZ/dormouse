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
uint64_t g_stop_inflight = 0;
std::wstring g_install_dir;

constexpr int kPollMs = 500;
constexpr int kPathScanMs = 5000;
constexpr int kInitialTailBytes = 512 * 1024;
constexpr int kMaxReadBytes = 2 * 1024 * 1024;
constexpr int kGameExitGraceMs = 5000;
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

// ── 雷神客户端窗口按钮 ───────────────────────────────────────────────────────
// 当前雷神版本会忽略从第二条 WebSocket 连接发来的 100007（回 code 200 但不执行），
// 真正可靠的是点客户端自己的按钮。相对坐标来自 leigod-guard 的实测位置：
//   · 大按钮（加速中显示红色计时）中心 ≈ (0.2981, 0.5413)，点击即「停止加速」；
//   · 右上角「暂停时长」中心 ≈ (0.8117, 0.0329)，弹窗「确定」≈ (0.42745, 0.68515)。
// 点之前先确认按钮仍是红色（暂停后变成「开启时长」或未加速时是白色「开始加速」，
// 这两种情况绝不点击，避免反向操作）。点完恢复光标、前台窗口和原本的窗口状态。
struct LeigodUiSession {
  HWND hwnd = nullptr;
  RECT rect{};
  bool was_visible = false;
  bool was_iconic = false;
  HWND previous_foreground = nullptr;
  POINT previous_cursor{};
};

bool window_process_is_leigod(HWND hwnd) {
  DWORD pid = 0;
  GetWindowThreadProcessId(hwnd, &pid);
  if (!pid) return false;
  const std::wstring image = process_image_path(pid);
  if (image.empty()) return false;
  return _wcsicmp(std::filesystem::path(image).filename().c_str(), L"leigod.exe") == 0;
}

BOOL CALLBACK enum_leigod_main_window(HWND hwnd, LPARAM raw) {
  if (!window_process_is_leigod(hwnd)) return TRUE;
  wchar_t cls[128] = {0};
  if (GetClassNameW(hwnd, cls, 128) == 0 || _wcsicmp(cls, L"Chrome_WidgetWin_1") != 0) {
    return TRUE;
  }
  RECT rect{};
  if (!GetWindowRect(hwnd, &rect)) return TRUE;
  const long long area = static_cast<long long>(rect.right - rect.left) *
                         static_cast<long long>(rect.bottom - rect.top);
  auto* best = reinterpret_cast<std::pair<HWND, long long>*>(raw);
  if (area > best->second) {
    best->first = hwnd;
    best->second = area;
  }
  return TRUE;
}

HWND find_leigod_main_window() {
  std::pair<HWND, long long> best{nullptr, 0};
  EnumWindows(enum_leigod_main_window, reinterpret_cast<LPARAM>(&best));
  return best.first;
}

BOOL CALLBACK enum_leigod_visible_window(HWND hwnd, LPARAM raw) {
  if (!IsWindowVisible(hwnd) || !window_process_is_leigod(hwnd)) return TRUE;
  RECT rect{};
  if (!GetWindowRect(hwnd, &rect)) return TRUE;
  if (rect.right - rect.left < 80 || rect.bottom - rect.top < 50) return TRUE;
  reinterpret_cast<std::vector<HWND>*>(raw)->push_back(hwnd);
  return TRUE;
}

std::vector<HWND> leigod_visible_windows() {
  std::vector<HWND> windows;
  EnumWindows(enum_leigod_visible_window, reinterpret_cast<LPARAM>(&windows));
  return windows;
}

bool prepare_leigod_ui(LeigodUiSession& ui) {
  ui.hwnd = find_leigod_main_window();
  if (!ui.hwnd) return false;
  ui.was_visible = IsWindowVisible(ui.hwnd) != FALSE;
  ui.was_iconic = IsIconic(ui.hwnd) != FALSE;
  if (!ui.was_visible) {
    ShowWindow(ui.hwnd, SW_SHOW);
    Sleep(300);
  }
  if (ui.was_iconic) {
    ShowWindow(ui.hwnd, SW_RESTORE);
    Sleep(300);
  }
  if (!IsWindowVisible(ui.hwnd) || IsIconic(ui.hwnd)) return false;
  ui.previous_foreground = GetForegroundWindow();
  GetCursorPos(&ui.previous_cursor);
  BringWindowToTop(ui.hwnd);
  SetForegroundWindow(ui.hwnd);
  SwitchToThisWindow(ui.hwnd, TRUE);
  Sleep(350);
  if (!GetWindowRect(ui.hwnd, &ui.rect)) return false;
  return ui.rect.right - ui.rect.left >= 400 && ui.rect.bottom - ui.rect.top >= 300;
}

void restore_leigod_ui(const LeigodUiSession& ui) {
  SetCursorPos(ui.previous_cursor.x, ui.previous_cursor.y);
  if (ui.previous_foreground && IsWindow(ui.previous_foreground)) {
    SetForegroundWindow(ui.previous_foreground);
    if (GetForegroundWindow() != ui.previous_foreground) {
      SwitchToThisWindow(ui.previous_foreground, TRUE);
    }
  }
  if (!ui.was_visible) {
    ShowWindow(ui.hwnd, SW_HIDE);
  } else if (ui.was_iconic) {
    ShowWindow(ui.hwnd, SW_MINIMIZE);
  }
}

// 在窗口的给定相对区域内找红色按钮（「暂停时长」或加速中的红色计时按钮），
// 返回红色像素包围盒中心。找不到或面积太小就返回 false，绝不盲点。
bool find_red_button_center(const RECT& rect, double x0, double y0, double x1, double y1,
                            int& out_x, int& out_y) {
  const int left = rect.left + static_cast<int>((rect.right - rect.left) * x0);
  const int right = rect.left + static_cast<int>((rect.right - rect.left) * x1);
  const int top = rect.top + static_cast<int>((rect.bottom - rect.top) * y0);
  const int bottom = rect.top + static_cast<int>((rect.bottom - rect.top) * y1);
  for (int attempt = 0; attempt < 3; ++attempt) {
    HDC dc = GetDC(nullptr);
    if (!dc) return false;
    int min_x = INT_MAX, min_y = INT_MAX, max_x = INT_MIN, max_y = INT_MIN;
    int count = 0;
    for (int y = top; y <= bottom; y += 4) {
      for (int x = left; x <= right; x += 4) {
        const COLORREF color = GetPixel(dc, x, y);
        if (color == CLR_INVALID) continue;
        const int r = GetRValue(color);
        const int g = GetGValue(color);
        const int b = GetBValue(color);
        if (r > 90 && r - g > 30 && r - b > 30) {
          ++count;
          min_x = std::min(min_x, x);
          max_x = std::max(max_x, x);
          min_y = std::min(min_y, y);
          max_y = std::max(max_y, y);
        }
      }
    }
    ReleaseDC(nullptr, dc);
    if (count >= 30) {
      out_x = (min_x + max_x) / 2;
      out_y = (min_y + max_y) / 2;
      return true;
    }
    Sleep(200);
  }
  return false;
}

int bright_pixel_ratio(const RECT& rect, double rx, double ry) {
  const int cx = rect.left + static_cast<int>((rect.right - rect.left) * rx);
  const int cy = rect.top + static_cast<int>((rect.bottom - rect.top) * ry);
  HDC dc = GetDC(nullptr);
  if (!dc) return 0;
  int bright = 0;
  int total = 0;
  for (int dx = -20; dx <= 20; dx += 2) {
    for (int dy = -10; dy <= 10; dy += 2) {
      const COLORREF color = GetPixel(dc, cx + dx, cy + dy);
      if (color == CLR_INVALID) continue;
      if (GetRValue(color) > 170 && GetGValue(color) > 170 && GetBValue(color) > 170) ++bright;
      ++total;
    }
  }
  ReleaseDC(nullptr, dc);
  return total ? bright * 100 / total : 0;
}

void click_screen_point(int x, int y) {
  SetCursorPos(x, y);
  Sleep(60);
  INPUT inputs[2] = {};
  inputs[0].type = INPUT_MOUSE;
  inputs[0].mi.dwFlags = MOUSEEVENTF_LEFTDOWN;
  inputs[1].type = INPUT_MOUSE;
  inputs[1].mi.dwFlags = MOUSEEVENTF_LEFTUP;
  SendInput(2, inputs, sizeof(INPUT));
  Sleep(80);
}

bool click_leigod_stop_acceleration(const std::function<bool()>& still_current) {
  LeigodUiSession ui;
  if (!prepare_leigod_ui(ui)) return false;
  bool clicked = false;
  int cx = 0, cy = 0;
  if (find_red_button_center(ui.rect, 0.15, 0.45, 0.65, 0.63, cx, cy) && still_current()) {
    click_screen_point(cx, cy);
    clicked = true;
  }
  Sleep(120);
  restore_leigod_ui(ui);
  return clicked;
}

bool click_leigod_pause_time(const std::function<bool()>& still_current) {
  LeigodUiSession ui;
  if (!prepare_leigod_ui(ui)) return false;
  const std::vector<HWND> before = leigod_visible_windows();
  bool clicked = false;
  int px = 0, py = 0;
  if (find_red_button_center(ui.rect, 0.70, 0.0, 0.95, 0.09, px, py) && still_current()) {
    click_screen_point(px, py);
    clicked = true;
    bool dialog = false;
    for (int attempt = 0; attempt < 20 && !dialog; ++attempt) {
      Sleep(100);
      const auto now = leigod_visible_windows();
      for (HWND hwnd : now) {
        if (hwnd == ui.hwnd) continue;
        if (std::find(before.begin(), before.end(), hwnd) == before.end()) {
          dialog = true;
          break;
        }
      }
      if (!dialog && attempt >= 3 && bright_pixel_ratio(ui.rect, 0.42745, 0.68515) >= 60) {
        dialog = true;
      }
    }
    if (dialog) {
      Sleep(150);
      const int cx = ui.rect.left + static_cast<int>((ui.rect.right - ui.rect.left) * 0.42745);
      const int cy = ui.rect.top + static_cast<int>((ui.rect.bottom - ui.rect.top) * 0.68515);
      click_screen_point(cx, cy);
    }
  }
  Sleep(120);
  restore_leigod_ui(ui);
  return clicked;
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

bool current_unlocked(const SessionContext& session) {
  return !g_stop && g_session && g_last_poll_ms != 0 &&
         GetTickCount64() - g_last_poll_ms <= kMaxSessionAgeMs &&
         leigod_automation::same_session(*g_session, session);
}

std::optional<SessionContext> current_session() {
  std::lock_guard<std::mutex> lock(g_mutex);
  return g_session && current_unlocked(*g_session) ? g_session : std::nullopt;
}

bool is_current_session(const SessionContext& session) {
  std::lock_guard<std::mutex> lock(g_mutex);
  return current_unlocked(session);
}

std::wstring install_directory() {
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_install_dir.empty()) return g_install_dir;
  }
  return leigod_install_dir();
}

enum class SessionLookup { Found, None, Stale, Aborted };

// 刚退出游戏时日志可能短暂读不到：给监视器几秒钟恢复，不能假装已经停止/没有加速。
SessionLookup wait_for_session_status(const std::atomic<bool>& abort,
                                      std::optional<SessionContext>& out) {
  const uint64_t started = GetTickCount64();
  for (;;) {
    if (abort.load()) return SessionLookup::Aborted;
    out = current_session();
    if (out) return SessionLookup::Found;
    bool stale = false;
    {
      std::lock_guard<std::mutex> lock(g_mutex);
      stale = g_session.has_value();
    }
    if (!stale) return SessionLookup::None;
    if (GetTickCount64() - started >= 3000) return SessionLookup::Stale;
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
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
  // 当前雷神版本不一定生成 baseurl.json，SDK 固定在本机 10908 端口监听
  // WebSocket（与客户端同款私有协议）。baseurl.json 存在时仍优先用其中的地址。
  url = L"ws://127.0.0.1:10908";
  return true;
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

constexpr const char* kSdkHandshake1 = R"({"method":100020,"param":{},"id":1})";
constexpr const char* kSdkHandshake2 = R"({"method":100033,"param":{},"id":1})";

bool send_sdk_commands(const std::wstring& install_dir,
                       const std::function<bool()>& still_current,
                       const std::vector<std::string>& commands) {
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
  bool ok = true;
  for (const auto& command : commands) {
    if (!still_current() || !send_json(command) || !receive_one()) {
      ok = false;
      break;
    }
  }
  WinHttpWebSocketClose(websocket, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, nullptr, 0);
  WinHttpCloseHandle(websocket);
  WinHttpCloseHandle(connect);
  WinHttpCloseHandle(session);
  return ok;
}

bool stop_acceleration(const std::wstring& install_dir,
                       const std::function<bool()>& still_current) {
  // 客户端「停止加速」按钮同款报文：game_id=-1 表示停止全部加速。
  // 不能拿当前会话 game_id 配 "_reason":"other"：SDK 会回 code 200 却什么都不做。
  // 调用方已按触发软件确认过当前会话，still_current 在发送前再次确认会话未变。
  return send_sdk_commands(install_dir, still_current,
                           {kSdkHandshake1, kSdkHandshake2,
                            leigod_automation::stop_all_payload()});
}

// 客户端「暂停时长」按钮的 SDK 侧报文：先清掉启动信息并通知 SDK，再发 timePause 的 100007。
bool pause_session_acceleration(const std::wstring& install_dir, const std::string& game_id,
                                const std::function<bool()>& still_current) {
  int game = 0;
  try {
    size_t consumed = 0;
    game = std::stoi(game_id, &consumed);
    if (consumed != game_id.size() || game <= 0) return false;
  } catch (...) {
    return false;
  }
  const std::string payload = leigod_automation::time_pause_payload(game);
  if (payload.empty()) return false;
  return send_sdk_commands(
      install_dir, still_current,
      {kSdkHandshake1, kSdkHandshake2,
       R"({"method":100019,"param":{"op":0,"platform_id":"","platform_process":"","game_process":"","launch_path":""},"id":1})",
       R"({"method":100030,"param":{},"id":1})", payload});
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

struct StopClaim {
  uint64_t session_id;
  ~StopClaim() {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_stop_inflight == session_id) g_stop_inflight = 0;
  }
};

NodeOutcome end_session(const SessionContext& session, const std::atomic<bool>& abort,
                        bool time_pause) {
  if (session.session_id == 0 || session.game_id.empty()) return {false, "缺少有效的雷神会话"};
  std::wstring install_dir;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_last_stopped_session == session.session_id) {
      return {true, time_pause ? "已暂停雷神时长并结束本次加速" : "已确认雷神停止本次加速"};
    }
    if (!current_unlocked(session)) return {false, "雷神加速会话已改变"};
    if (g_stop_inflight != 0) return {false, "已有雷神结束加速请求正在执行"};
    g_stop_inflight = session.session_id;
    install_dir = g_install_dir;
  }
  StopClaim claim{session.session_id};
  const auto still_current = [&] { return !abort.load() && is_current_session(session); };
  // 优先点客户端自己的按钮（停止加速 / 暂停时长）：当前雷神版本会忽略第二条
  // WebSocket 连接发来的 100007（回 200 但不执行）。窗口找不到或按钮不是红色时
  // 才退回 SDK 报文，兼容旧版本或窗口被完全遮住的情况。
  bool clicked = false;
  if (time_pause) clicked = click_leigod_pause_time(still_current);
  // 暂停按钮可能因为客户端界面已同步而变成「开启时长」；账号已经暂停时，
  // 退而点击「停止加速」按钮同样能结束会话。
  if (!clicked) clicked = click_leigod_stop_acceleration(still_current);
  bool sdk_sent = false;
  if (clicked) {
    debug_log::append(L"leigod.log", std::string(time_pause ? "timePause via ui click game_id="
                                                            : "stop via ui click game_id=") +
                                         session.game_id);
  } else {
    sdk_sent = time_pause
        ? pause_session_acceleration(install_dir, session.game_id, still_current)
        : stop_acceleration(install_dir, still_current);
  }
  if (!clicked && !sdk_sent) {
    {
      std::lock_guard<std::mutex> lock(g_mutex);
      if (g_last_stopped_session == session.session_id) {
        return {true, time_pause ? "已暂停雷神时长并结束本次加速" : "已确认雷神停止本次加速"};
      }
    }
    debug_log::append(L"leigod.log",
                      std::string(time_pause ? "timePause request failed game_id="
                                             : "stop request failed game_id=") +
                          session.game_id);
    return {false, time_pause ? "雷神本地 SDK 暂停加速请求发送失败或会话已改变"
                              : "雷神本地 SDK 关闭请求发送失败或会话已改变"};
  }
  const uint64_t started = GetTickCount64();
  for (;;) {
    if (abort.load()) return {false, "执行已中断"};
    // 点击后 2.5 秒仍未确认时，再补发一次 SDK 报文（旧版本可能只有 SDK 通道生效）。
    if (clicked && !sdk_sent && GetTickCount64() - started >= 2500) {
      sdk_sent = time_pause
          ? pause_session_acceleration(install_dir, session.game_id, still_current)
          : stop_acceleration(install_dir, still_current);
    }
    {
      std::lock_guard<std::mutex> lock(g_mutex);
      if (g_last_stopped_session == session.session_id) {
        debug_log::append(L"leigod.log",
                          std::string(time_pause ? "confirmed timePause stop game_id="
                                                 : "confirmed stop game_id=") +
                              session.game_id);
        return {true, time_pause ? "已暂停雷神时长并结束本次加速" : "已确认雷神停止本次加速"};
      }
      if (g_stop || g_generation != session.session_id) return {false, "雷神加速会话已改变"};
    }
    if (GetTickCount64() - started >= kStopConfirmationMs) {
      return {false, time_pause ? "已发送暂停请求，但未收到本次会话停止确认"
                                : "已发送关闭加速请求，但未收到本次会话停止确认"};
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
      const bool pause = node.kind == NodeKind::PauseLeigod;
      const std::string process_name = profile_process(*profile);
      std::optional<SessionContext> active;
      const auto lookup = wait_for_session_status(abort, active);
      if (lookup == SessionLookup::Aborted) return {false, "执行已中断"};
      if (lookup == SessionLookup::Stale) {
        return {false, "雷神加速状态暂时不可用，请稍后重试"};
      }
      bool should_end = false;
      if (lookup == SessionLookup::Found) {
        const auto decision = leigod_automation::decide_stop_session(active, process_name);
        if (decision == leigod_automation::StopSessionDecision::OtherGame) {
          return {false, "当前雷神加速的不是目标软件"};
        }
        should_end = decision == leigod_automation::StopSessionDecision::Stop;
      }
      if (!pause) {
        // 已经停止（或从未开始）：视为完成，后续音量/亮度节点继续执行。
        if (!should_end) return {true, "雷神当前未在加速该软件"};
        return end_session(*active, abort, false);
      }
      // 暂停时长是账号状态：即使当前没有加速会话也要暂停，避免时长继续流逝。
      std::string pause_error;
      if (!pause_account_time(install_directory(), pause_error)) {
        debug_log::append(L"leigod.log", "pause time failed: " + pause_error);
        return {false, pause_error};
      }
      debug_log::append(L"leigod.log", "account pause requested");
      if (!should_end) return {true, "已暂停雷神时长"};
      const auto ended = end_session(*active, abort, true);
      if (!ended.ok) return {false, "已暂停雷神时长，但" + ended.message};
      return ended;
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
