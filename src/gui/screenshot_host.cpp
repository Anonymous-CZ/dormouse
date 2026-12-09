// 截图功能装配实现。
#include "gui/screenshot_host.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <psapi.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <string>
#include <vector>

#include "config_store.h"
#include "gui/debug_log.h"
#include "gui/hotkey_math.h"
#include "gui/overlays.h"
#include "gui/pin_window.h"
#include "gui/runtime.h"
#include "gui/screenshot_naming.h"
#include "gui/screenshot_overlay.h"
#include "gui/screenshot_scroll.h"
#include "gui/ui_ids.h"
#include "screenshot/capture.h"
#include "screenshot/image_io.h"

namespace gui::screenshot_host {
namespace {

// 覆盖层结束回调需要写回 UiState（诊断行 / 上次错误），而回调签名是 C 风格函数指针。
// 只保存当前正在截图的那个 UiState 指针：截图是**独占**的（同一时刻只有一个覆盖层），
// 且全程在 UI 线程，因此不存在悬垂以外的风险；teardown 时清空。
UiState* g_state = nullptr;

std::wstring utf8_to_wide(const std::string& s) {
  if (s.empty()) return std::wstring();
  const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
  if (n <= 0) return std::wstring();
  std::wstring w(static_cast<std::size_t>(n), L'\0');
  ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
  return w;
}

std::string wide_to_utf8(const std::wstring& w) {
  if (w.empty()) return std::string();
  const int n = ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0,
                                      nullptr, nullptr);
  if (n <= 0) return std::string();
  std::string s(static_cast<std::size_t>(n), '\0');
  ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr,
                        nullptr);
  return s;
}

// 截图链路的诊断日志（`<app_data>\screenshot.log`）。
//
// 为什么要有它：这条链路横跨「钩子 → 消息 → 抓屏 → 建窗 → 抢焦点」五段，任何一段在
// 用户机器上失灵都只会表现成「按了没反应」，没有日志就只能靠猜（提权窗口那次就是这样）。
// 只记事件与结论、不记画面内容；超过 256KB 直接重来，不需要滚动归档。
void log_line(const std::string& line) { debug_log::append(L"screenshot.log", line); }

void push_toast(const std::string& text, Tone tone) {
  toast_queue().push(text, tone);
  runtime::invalidate();
}

// UI 上显示的是「文件名」，比较时只看进程名尾段并忽略大小写。
bool list_contains_process(const std::string& list, const std::string& exe_name) {
  if (list.empty() || exe_name.empty()) return false;
  std::string lower_exe;
  lower_exe.reserve(exe_name.size());
  for (char c : exe_name) {
    lower_exe.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  std::size_t start = 0;
  while (start <= list.size()) {
    const std::size_t pos = list.find('|', start);
    std::string part = (pos == std::string::npos) ? list.substr(start) : list.substr(start, pos - start);
    // 去首尾空白（用户手输 `a.exe | b.exe` 很常见）
    while (!part.empty() && (part.front() == ' ' || part.front() == '\t')) part.erase(part.begin());
    while (!part.empty() && (part.back() == ' ' || part.back() == '\t')) part.pop_back();
    std::string lower_part;
    lower_part.reserve(part.size());
    for (char c : part) {
      lower_part.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    if (!lower_part.empty() && lower_part == lower_exe) return true;
    if (pos == std::string::npos) break;
    start = pos + 1;
  }
  return false;
}

std::string foreground_exe_name() {
  const HWND fg = ::GetForegroundWindow();
  if (fg == nullptr) return std::string();
  DWORD pid = 0;
  ::GetWindowThreadProcessId(fg, &pid);
  if (pid == 0) return std::string();
  HANDLE proc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (proc == nullptr) return std::string();
  wchar_t path[MAX_PATH * 2] = {0};
  DWORD size = static_cast<DWORD>(sizeof(path) / sizeof(path[0]));
  std::string out;
  if (::QueryFullProcessImageNameW(proc, 0, path, &size)) {
    const std::wstring full(path, size);
    const std::size_t slash = full.find_last_of(L"\\/");
    const std::wstring name = (slash == std::wstring::npos) ? full : full.substr(slash + 1);
    out = wide_to_utf8(name);
  }
  ::CloseHandle(proc);
  return out;
}

bool foreground_is_fullscreen() {
  const HWND fg = ::GetForegroundWindow();
  if (fg == nullptr) return false;
  if (fg == runtime::main_hwnd.load(std::memory_order_relaxed)) return false;
  RECT wr{};
  if (!::GetWindowRect(fg, &wr)) return false;
  const HMONITOR mon = ::MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST);
  if (mon == nullptr) return false;
  MONITORINFO mi{};
  mi.cbSize = sizeof(mi);
  if (!::GetMonitorInfoW(mon, &mi)) return false;
  return wr.left <= mi.rcMonitor.left && wr.top <= mi.rcMonitor.top &&
         wr.right >= mi.rcMonitor.right && wr.bottom >= mi.rcMonitor.bottom;
}

// 「让出热键」判定。两条规则都是**用户显式打开**才生效（默认关闭）：
// 全屏程序（游戏 / 播放器）与名单里的程序（比如另一个截图工具）。
bool should_yield(const UiState& st) {
  if (screenshot_overlay::active()) return false;
  if (st.screenshot.block_fullscreen && foreground_is_fullscreen()) return true;
  if (!st.screenshot.block_apps.empty()) {
    const std::string exe = foreground_exe_name();
    if (list_contains_process(st.screenshot.block_apps, exe)) return true;
  }
  return false;
}

screenshot_overlay::Options build_options(const UiState& st) {
  screenshot_overlay::Options opt;
  opt.backend = st.screenshot.backend;
  opt.detect_level = st.screenshot.detect_level;
  opt.theme = st.screenshot.theme;
  opt.exit_ask = st.screenshot.exit_ask;
  opt.save_dir = utf8_to_wide(st.screenshot.save_dir);
  opt.name_template = st.screenshot.name_template;
  opt.format = screenshot_naming::format_at(st.screenshot.format);
  opt.jpeg_quality = st.screenshot.jpeg_quality;
  opt.also_save = st.screenshot.also_save;
  opt.pin_top = st.screenshot.pin_top;
  opt.pin_border = st.screenshot.pin_border;
  opt.color = 0xFFFF3B30;
  opt.thickness = 3;
  return opt;
}

void refresh_diagnostics(UiState& st) {
  const screenshot_overlay::Diagnostics& diag = screenshot_overlay::diagnostics();
  st.screenshot.diag_backend = diag.backend_used;
  st.screenshot.diag_note = diag.note;
  st.screenshot.diag_ms = diag.grab_ms;
  st.screenshot.diag_monitors = diag.monitor_count;
}

// 长截图触发监听状态（定义在结束回调之前 —— 回调里要用）。
struct ScrollWatch {
  HWND target = nullptr;  // 截图目标窗口（armed 时的前台）
  RECT sel{};
  HHOOK mouse = nullptr;
  HHOOK kbd = nullptr;
  UINT_PTR timer = 0;
  bool armed = false;
  UiState* state = nullptr;
  UiState* pending = nullptr;  // 武装延迟期暂存的 UiState（arm_timeout 里取用）
} g_watch;

// 钩子命中后待启动的会话（3.33.1）。钩子回调只往这里塞参数 + 投递 kMsgScrollStart，
// 真正的 begin() 在 UI 线程的消息处理里做 —— 抓屏 + 建窗是慢活，留在钩子链上会拖住
// 整个输入（用户侧表现就是「滚了没反应」，且超时会被系统静默摘钩）。
struct ScrollStart {
  RECT sel{};
  UiState* state = nullptr;
  bool pending = false;
} g_start;

// 前置声明：监听实现在文件下方，但被结束回调调用。
void watch_arm(UiState& st);
void watch_disarm();

void on_overlay_finished(void* /*ctx*/, const std::string& message, bool error_like) {
  if (g_state != nullptr) {
    refresh_diagnostics(*g_state);
    if (error_like) {
      g_state->screenshot.last_error = message;
    } else {
      g_state->screenshot.last_error.clear();
    }
    // 长截图触发（3.31.0）：开关开启且本次**真的完成了截图**（复制/保存/贴图）
    // 才有后续滚动意图。取消（Esc）error_like 也是 false，必须用 captured 区分。
    if (g_state->screenshot.long_on_scroll) {
      const screenshot_overlay::Diagnostics& diag = screenshot_overlay::diagnostics();
      if (diag.captured && diag.last_sel.right - diag.last_sel.left >= 32 &&
          diag.last_sel.bottom - diag.last_sel.top >= 32) {
        // 武装延迟：此刻覆盖层窗口**还没销毁**，GetForegroundWindow 仍是
        // 覆盖层自己 —— 直接武装会把 target 记成覆盖层句柄，之后比对永远不等，
        // 表现为「滚轮没反应」。推迟到 arm_timeout（覆盖层已销毁、前台已归位）。
        g_watch.sel = diag.last_sel;
        g_watch.pending = g_state;
        const HWND main = runtime::main_hwnd.load();
        if (main != nullptr && ::IsWindow(main)) {
          ::SetTimer(main, kArmTimerId, 150, nullptr);
        } else {
          watch_arm(*g_state);
        }
      }
    }
  }
  log_line(std::string("finish: ") + (error_like ? "error " : "ok ") + message);
  if (!message.empty()) push_toast(message, error_like ? Tone::Danger : Tone::Success);
  runtime::invalidate();
}

// ── 长截图触发：截图完成后 3 秒滚动监听（3.31.0）──
//
// 为什么要「前台窗口比对」+「3 秒窗口」：截图完成后用户可能马上去别的窗口滚动 /
// 按 PageDown 看别的东西 —— 那不是长截图意图。两条规则把误触发压到最低：
// 只认向下滚动/翻页、前台必须仍是截图目标窗口、3 秒不滚动自动解除。
// 监听本身零打扰：不滚动就是普通截图，钩子在 3 秒后被安静卸掉。
void watch_disarm() {
  if (g_watch.mouse != nullptr) {
    ::UnhookWindowsHookEx(g_watch.mouse);
    g_watch.mouse = nullptr;
  }
  if (g_watch.kbd != nullptr) {
    ::UnhookWindowsHookEx(g_watch.kbd);
    g_watch.kbd = nullptr;
  }
  if (g_watch.timer != 0) {
    const HWND main = runtime::main_hwnd.load();
    if (main != nullptr && ::IsWindow(main)) ::KillTimer(main, g_watch.timer);
    g_watch.timer = 0;
  }
  if (g_watch.pending != nullptr) {
    const HWND main = runtime::main_hwnd.load();
    if (main != nullptr && ::IsWindow(main)) ::KillTimer(main, kArmTimerId);
    g_watch.pending = nullptr;
  }
  g_start = ScrollStart{};  // 已投递但还没被处理的启动请求一并作废
  g_watch.armed = false;
  g_watch.target = nullptr;
  g_watch.state = nullptr;
}

// **只在低级钩子回调里调用**：除了两处赋值与一次 PostMessage，什么都别加。
// 会话启动（整屏抓屏 + 建三个窗口）留在钩子链上会拖住整个输入队列，
// 超过 LowLevelHooksTimeout 还会被系统静默摘钩（见 hotkey_host.h 第 1 条）。
void watch_fire() {
  if (g_start.pending) return;  // 已经投递过，等 UI 线程取走
  const HWND main = runtime::main_hwnd.load();
  if (main == nullptr) return;
  g_start.sel = g_watch.sel;
  g_start.state = g_watch.state;
  if (!::PostMessageW(main, kMsgScrollStart, 0, 0)) return;
  g_start.pending = true;
}

LRESULT CALLBACK watch_mouse(int code, WPARAM wp, LPARAM lp) {
  if (code >= 0 && wp == WM_MOUSEWHEEL && !g_start.pending) {
    const auto* info = reinterpret_cast<const MSLLHOOKSTRUCT*>(lp);
    // 滚轮**向下**（sniplite 同款：向下 = 页面往下翻 = 长截图意图）。
    if (info != nullptr && hotkey_math::signed_wheel_delta(info->mouseData) < 0 &&
        ::GetForegroundWindow() == g_watch.target) {
      watch_fire();
    }
  }
  return ::CallNextHookEx(nullptr, code, wp, lp);
}

LRESULT CALLBACK watch_kbd(int code, WPARAM wp, LPARAM lp) {
  if (code >= 0 && wp == WM_KEYDOWN && !g_start.pending) {
    const auto* info = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lp);
    if (info != nullptr && ::GetForegroundWindow() == g_watch.target &&
        (info->vkCode == VK_DOWN || info->vkCode == VK_NEXT || info->vkCode == VK_SPACE)) {
      watch_fire();
    }
  }
  return ::CallNextHookEx(nullptr, code, wp, lp);
}

void watch_arm(UiState& st) {
  if (g_watch.armed || g_watch.pending != nullptr) return;
  const screenshot_overlay::Diagnostics& diag = screenshot_overlay::diagnostics();
  g_watch.sel = diag.last_sel;
  g_watch.state = &st;
  g_watch.target = ::GetForegroundWindow();  // 覆盖层已关，前台回到截图目标
  g_watch.mouse = ::SetWindowsHookExW(WH_MOUSE_LL, watch_mouse, ::GetModuleHandleW(nullptr), 0);
  g_watch.kbd = ::SetWindowsHookExW(WH_KEYBOARD_LL, watch_kbd, ::GetModuleHandleW(nullptr), 0);
  const HWND main = runtime::main_hwnd.load();
  if (main != nullptr && g_watch.mouse != nullptr && g_watch.kbd != nullptr) {
    g_watch.timer = ::SetTimer(main, kWatchTimerId, 3000, nullptr);
  }
  g_watch.armed = g_watch.timer != 0;
  if (!g_watch.armed) {
    watch_disarm();
    log_line("watch: 武装失败（钩子或定时器）");
  } else {
    log_line("watch: 已武装（3 秒内向下滚动/翻页进入长截图）");
  }
}

}  // namespace

void begin_scroll_session() {
  if (!g_start.pending) return;
  const RECT sel = g_start.sel;
  UiState* st = g_start.state;
  g_start = ScrollStart{};
  watch_disarm();  // 会话接管后不再需要监听钩子与 3 秒窗口
  if (st == nullptr) return;
  screenshot_scroll::Options opt;
  opt.save_dir = utf8_to_wide(st->screenshot.save_dir);
  opt.name_template = st->screenshot.name_template;
  opt.format = screenshot_naming::format_at(st->screenshot.format);
  opt.jpeg_quality = st->screenshot.jpeg_quality;
  opt.also_save = st->screenshot.also_save;
  std::string error;
  if (!screenshot_scroll::begin(sel, opt, error)) {
    push_toast(error.empty() ? "长截图启动失败" : error, Tone::Danger);
    log_line("watch: 启动失败 " + error);
    return;
  }
  log_line("watch: 检测到滚动，进入长截图会话");
}

bool start(UiState& st) {
  if (screenshot_overlay::active()) return false;
  // 连点保护：钩子那边已经抑制了长按重复，这里再兜一层 —— 上一次关窗后 400ms 内的
  // 触发一律丢掉，避免「取消截图之后自己又截一张」。
  static int64_t last_start_ms = 0;
  const int64_t now = static_cast<int64_t>(::GetTickCount64());
  if (last_start_ms != 0 && now - last_start_ms < 400) {
    log_line("start: 忽略（距上次 <400ms）");
    return false;
  }
  last_start_ms = now;

  g_state = &st;
  screenshot_overlay::set_finish_callback(&on_overlay_finished, nullptr);

  std::string error;
  if (!screenshot_overlay::begin(build_options(st), error)) {
    st.screenshot.last_error = error;
    log_line("begin: 失败 " + error);
    push_toast(error.empty() ? "截图失败" : ("截图失败：" + error), Tone::Danger);
    return false;
  }
  refresh_diagnostics(st);
  const screenshot_overlay::Diagnostics& d = screenshot_overlay::diagnostics();
  log_line("begin: ok backend=" + d.backend_used + " " + std::to_string(d.grab_ms) + "ms tiles=" +
           std::to_string(d.monitor_count) + " activated=" + (d.activated ? "1" : "0") +
           (d.note.empty() ? std::string() : (" note=" + d.note)));
  st.screenshot.last_error.clear();
  return true;
}

void capture_now(UiState& st) {
  if (screenshot_overlay::active()) return;
  if (should_yield(st)) {
    // 让出时不弹窗也不截图 —— 用户明确要求「这个前台程序在跑时别响应热键」。
    // 但**页面按钮**触发时仍然要解释一下，否则点了没反应。这里不区分来源：
    // 让出规则只由配置决定，按钮点击时用户自己会看到「没反应」，配置就写在下方一行。
    st.screenshot.last_error = "当前前台程序按设置让出了截图热键（可在「行为」里调整）";
    runtime::invalidate();
    return;
  }
  start(st);
}

void quick_capture(UiState& st) {
  if (screenshot_overlay::active()) return;
  if (should_yield(st)) {
    st.screenshot.last_error = "当前前台程序按设置让出了截图热键（可在「行为」里调整）";
    return;
  }

  const screenshot_overlay::Options opt = build_options(st);
  const std::string backend = (opt.backend == "auto") ? "dxgi" : opt.backend;
  screenshot::Snapshot snap;
  std::string error;
  if (!screenshot::take(backend, snap, error)) {
    st.screenshot.last_error = error;
    push_toast("快速截图失败：" + error, Tone::Danger);
    return;
  }
  refresh_diagnostics(st);

  // 光标所在显示器（多屏时「快速截图」的通行语义就是这一块屏）。
  POINT pt{};
  ::GetCursorPos(&pt);
  RECT region = snap.rect();
  for (const screenshot::MonitorTile& tile : snap.tiles) {
    RECT rc = tile.rc;
    if (::PtInRect(&rc, pt)) {
      region = rc;
      break;
    }
  }

  const std::vector<gui::annot_math::Shape> no_shapes;
  const std::wstring target = screenshot::image_io::resolve_target(
      opt.save_dir, opt.name_template, opt.format);
  std::string save_error;
  const bool saved = screenshot::image_io::save_region(snap, no_shapes, region, target, opt.format,
                                                      opt.jpeg_quality, save_error);
  std::string copy_error;
  const bool copied = screenshot::image_io::copy_region(nullptr, snap, no_shapes, region, copy_error);
  screenshot::free_snapshot(snap);

  if (saved && copied) {
    push_toast("快速截图已保存并复制：" + wide_to_utf8(target), Tone::Success);
  } else if (saved) {
    push_toast("快速截图已保存（剪贴板写入失败：" + copy_error + "）", Tone::Caution);
  } else if (copied) {
    push_toast("已复制，但保存失败：" + save_error, Tone::Danger);
  } else {
    push_toast("快速截图失败：" + (save_error.empty() ? copy_error : save_error), Tone::Danger);
  }
}

void on_hotkey(UiState& st, int action) {
  // 记一条入口日志：前台是谁、当前是否在让出状态 —— 排查「某个程序前台时不生效」时
  // 这一行就能区分「钩子没触发」和「触发了但没弹窗」。
  log_line("hotkey action=" + std::to_string(action) + " fg=" + foreground_exe_name() +
           " yield=" + (should_yield(st) ? "1" : "0"));
  switch (static_cast<hotkey_math::Action>(action)) {
    case hotkey_math::Action::Screenshot:
      capture_now(st);
      break;
    case hotkey_math::Action::QuickCapture:
      quick_capture(st);
      break;
    case hotkey_math::Action::PinClipboard:
      pin_clipboard(st);
      break;
    case hotkey_math::Action::TogglePins:
      toggle_pins();
      break;
    default:
      break;
  }
}

void pin_clipboard(UiState& st) {
  POINT pt{};
  ::GetCursorPos(&pt);
  pin_window::Options opt;
  opt.topmost = st.screenshot.pin_top;
  opt.show_border = st.screenshot.pin_border;
  std::string error;
  if (!pin_window::show_pin_from_clipboard(pt, opt, error)) {
    push_toast(error.empty() ? "贴图失败" : error, Tone::Caution);
    return;
  }
  push_toast("已贴图（滚轮缩放 / Ctrl+滚轮调透明度 / 双击关闭）", Tone::Success);
}

void toggle_pins() {
  if (pin_window::count() == 0) {
    push_toast("当前没有贴图", Tone::Neutral);
    return;
  }
  pin_window::toggle_all_visible();
}

void probe_dxgi(UiState& st) {
  std::string reason;
  // 用户点「极速（DXGI）」/ 进页面重探 = 明确的「再试一次」，把失败冷却清掉。
  screenshot::clear_dxgi_cooldown();
  const bool ok = screenshot::dxgi_available(reason);
  st.screenshot.dxgi_checked = true;
  st.screenshot.dxgi_reason = ok ? std::string() : reason;
  runtime::invalidate();
}

void shutdown() {
  watch_disarm();  // 退出时若有武装中的监听，先卸钩再走清理序列
  screenshot_overlay::teardown();
  pin_window::teardown();
  g_state = nullptr;
}

void watch_timeout() { watch_disarm(); }

void arm_timeout() {
  if (g_watch.pending == nullptr) return;
  UiState* st = g_watch.pending;
  g_watch.pending = nullptr;
  watch_arm(*st);
}

}  // namespace gui::screenshot_host
