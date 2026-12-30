// 鼠标统计实现（钩子线程 + 原子计数）。契约与踩坑见 mouse_count.h 头部注释。
#include "mouse_count.h"

#include <array>
#include <atomic>
#include <cmath>
#include <mutex>
#include <stop_token>
#include <thread>

#include <windows.h>

#include "keyboard_heat_math.h"

namespace mouse_count {
namespace {

// 钩子线程自有消息（与 keyboard_count 的 0x81/0x82 错开，两套互不干扰）。
constexpr UINT kMsgSync = WM_APP + 0x85;
constexpr UINT kMsgQuit = WM_APP + 0x86;

// 单步物理位移上限（像素）。照搬 Tools3000 MouseHook::recordHookMessageStats：
// 超过它就不是手在动，而是 SetCursorPos 回中 / RDP 切屏 / 锁屏唤醒造成的跨屏瞬移。
constexpr double kMaxSingleStepPx = 2000.0;

// 日期缓存的刷新间隔。WM_MOUSEMOVE 在 1000Hz 游戏鼠标上每秒能来上千次，每次都
// GetLocalTime 纯属浪费；日期只需要「跨天能感知」，晚 1 秒归零对日统计没有任何影响
// （宿主 stats_host 的按日归并本来也是 200ms 心跳 + 10 秒防抖）。
constexpr ULONGLONG kDayCheckIntervalMs = 1000;

// 计数桶。顺序即 stats_daily 的字段顺序，别改。
enum ButtonIndex {
  kLeft = 0,
  kRight,
  kMiddle,
  kX1,
  kX2,
  kScroll,
  kButtonCount,
};

struct MouseState {
  // ── 计数与日期（钩子线程写；快照从 UI 线程读 → 全用原子量）──
  std::array<std::atomic<std::uint64_t>, kButtonCount> counts{};
  std::atomic<double> distance_px{0.0};
  std::atomic<int> day{0};  // 当前计数所属本地日期（YYYYMMDD，0 = 尚未初始化）

  // 跨天清零是「一天一次」的低频动作，用一把互斥量把清零串行化（热路径不取这把锁）。
  std::mutex reset_mutex;

  // ── 开关（任意线程写，钩子线程 relaxed 读）──
  std::atomic<bool> enabled{false};

  // ── 线程与句柄。**只有钩子线程碰 HHOOK 与 last_pt**，不需要原子量。──
  std::atomic<DWORD> thread_id{0};
  std::atomic<bool> thread_running{false};
  HHOOK hook = nullptr;
  std::atomic<bool> published_installed{false};

  // 上一次鼠标位置（轨迹累加的基准）：只有钩子线程读写。
  POINT last_pt{};
  bool has_last_pt = false;

  // 日期缓存：只有钩子线程读写（快照 / 重置走 UI 线程，直接调 local_day() 不碰这两个字段）。
  int cached_day = 0;
  ULONGLONG last_day_check = 0;

  // 声明在全部共享状态之后：静态析构时 jthread 会先于它访问的状态销毁。
  std::jthread thread;
};

MouseState g;

// 当前本地日期（YYYYMMDD）。与 keyboard_count 同编码，跨天判定共用 should_clear_for_new_day。
int local_day() {
  SYSTEMTIME st;
  ::GetLocalTime(&st);
  return keyboard_heat::encode_day(st.wYear, st.wMonth, st.wDay);
}

// 钩子回调用的日期（1 秒节流）。**只有钩子线程调**。
// GetTickCount64 读的是共享页（无系统调用），所以每秒一次 GetLocalTime 的成本可以忽略；
// 而在回调里每次移动都取本地时间则会把 1000Hz 热路径拖成两次系统调用。
int cached_local_day() {
  const ULONGLONG now = ::GetTickCount64();
  if (g.last_day_check == 0 || now - g.last_day_check >= kDayCheckIntervalMs) {
    g.last_day_check = now;
    g.cached_day = local_day();
  }
  return g.cached_day;
}

// 若已跨天则清零并更新日期。首次（day == 0）只初始化不清零。任意线程可调。
void ensure_day(int today) {
  if (g.day.load(std::memory_order_relaxed) == today) return;
  std::lock_guard<std::mutex> lock(g.reset_mutex);
  const int stored = g.day.load(std::memory_order_relaxed);
  if (stored == today) return;
  if (keyboard_heat::should_clear_for_new_day(stored, today)) {
    for (auto& c : g.counts) c.store(0, std::memory_order_relaxed);
    g.distance_px.store(0.0, std::memory_order_relaxed);
  }
  g.day.store(today, std::memory_order_relaxed);
}

// 记一次按键点击（热路径：一次节流日期判定 + 一次原子加，无分配无 IO）。
void add_click(ButtonIndex which) {
  ensure_day(cached_local_day());
  g.counts[static_cast<std::size_t>(which)].fetch_add(1, std::memory_order_relaxed);
}

// 浮点原子累加（std::atomic<double> 没有 fetch_add）：CAS 循环，钩子线程独占写入方，
// 与快照线程的读竞争最多重试一两次。
void add_distance(double px) {
  if (!(px > 0.0)) return;
  double cur = g.distance_px.load(std::memory_order_relaxed);
  while (!g.distance_px.compare_exchange_weak(cur, cur + px, std::memory_order_relaxed)) {
  }
}

// ── 钩子回调（热路径，必须在毫秒级返回；只统计、永远放行）──

LRESULT CALLBACK mouse_hook_proc(int code, WPARAM wparam, LPARAM lparam) {
  if (code >= 0) {
    const auto* data = reinterpret_cast<MSLLHOOKSTRUCT*>(lparam);
    switch (wparam) {
      case WM_LBUTTONDOWN:
        add_click(kLeft);
        break;
      case WM_RBUTTONDOWN:
        add_click(kRight);
        break;
      case WM_MBUTTONDOWN:
        add_click(kMiddle);
        break;
      case WM_XBUTTONDOWN:
        // 侧键方向在高字（与 WM_XBUTTONUP 同一编码）。认不出的值直接忽略，不猜。
        switch (HIWORD(data->mouseData)) {
          case XBUTTON1:
            add_click(kX1);
            break;
          case XBUTTON2:
            add_click(kX2);
            break;
          default:
            break;
        }
        break;
      case WM_MOUSEWHEEL:
        // 与 Tools3000 StatsManager 的 scrolls 同口径：一次滚轮事件记 1，不区分上 / 下。
        add_click(kScroll);
        break;
      case WM_MOUSEMOVE: {
        const POINT pt = data->pt;
        if (g.has_last_pt) {
          const double dx = static_cast<double>(pt.x) - static_cast<double>(g.last_pt.x);
          const double dy = static_cast<double>(pt.y) - static_cast<double>(g.last_pt.y);
          if (std::fabs(dx) <= kMaxSingleStepPx && std::fabs(dy) <= kMaxSingleStepPx) {
            const double dist = std::sqrt(dx * dx + dy * dy);
            if (dist > 0.0) {
              ensure_day(cached_local_day());
              add_distance(dist);
            }
          }
        }
        g.last_pt = pt;
        g.has_last_pt = true;
        break;
      }
      default:
        break;
    }
  }
  // 永远放行：本模块只统计，不改变任何鼠标行为（不吞点击、不吞移动）。
  return CallNextHookEx(nullptr, code, wparam, lparam);
}

bool install_hook() {
  if (g.hook != nullptr) return true;
  g.hook = ::SetWindowsHookExW(WH_MOUSE_LL, mouse_hook_proc, ::GetModuleHandleW(nullptr), 0);
  g.published_installed.store(g.hook != nullptr, std::memory_order_relaxed);
  return g.hook != nullptr;
}

void uninstall_hook() {
  if (g.hook != nullptr) {
    ::UnhookWindowsHookEx(g.hook);
    g.hook = nullptr;
  }
  g.published_installed.store(false, std::memory_order_relaxed);
  // 卸钩即丢掉位置基准：否则重新装钩后的第一次移动会把「上次停在哪」到当前位置的整段
  // 距离算成一次位移（而且那一段往往是跨屏的）。
  g.has_last_pt = false;
}

// 按当前开关差量装 / 卸钩（只在钩子线程上调用）。
void sync_hooks() {
  if (g.enabled.load(std::memory_order_relaxed)) {
    install_hook();
  } else {
    uninstall_hook();
  }
}

void hook_thread_main(HANDLE ready, std::stop_token stop_token) {
  g.thread_id.store(::GetCurrentThreadId(), std::memory_order_relaxed);
  std::stop_callback quit_on_stop(stop_token, [] {
    const DWORD tid = g.thread_id.load(std::memory_order_relaxed);
    if (tid != 0) PostThreadMessageW(tid, kMsgQuit, 0, 0);
  });
  // 线程起来先按当前开关同步一次（配置加载早于 start 时也能装上钩）。
  sync_hooks();
  if (ready != nullptr) SetEvent(ready);

  MSG msg;
  while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
    if (msg.message == kMsgSync) {
      sync_hooks();
      continue;
    }
    if (msg.message == kMsgQuit) break;
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
  uninstall_hook();
  g.thread_id.store(0, std::memory_order_relaxed);
  g.thread_running.store(false, std::memory_order_relaxed);
}

void request_sync() {
  const DWORD tid = g.thread_id.load(std::memory_order_relaxed);
  if (tid == 0) return;
  PostThreadMessageW(tid, kMsgSync, 0, 0);
}

}  // namespace

void start() {
  if (g.thread_running.load(std::memory_order_relaxed)) return;  // 幂等
  g.thread_running.store(true, std::memory_order_relaxed);

  HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  g.thread = std::jthread(
      [ready](std::stop_token stop_token) { hook_thread_main(ready, stop_token); });
  if (ready != nullptr) {
    WaitForSingleObject(ready, 2000);
    CloseHandle(ready);
  }
}

void stop() {
  if (g.thread.joinable()) {
    g.thread.request_stop();
    const DWORD tid = g.thread_id.load(std::memory_order_relaxed);
    if (tid != 0) PostThreadMessageW(tid, kMsgQuit, 0, 0);
    g.thread.join();
  }
  // 线程没起来（或已退出）时钩子也可能还挂着：补一次卸，确保不活过调用方。
  uninstall_hook();
  g.thread_running.store(false, std::memory_order_relaxed);
}

bool running() { return g.thread_running.load(std::memory_order_relaxed); }

void set_enabled(bool on) {
  g.enabled.store(on, std::memory_order_relaxed);
  request_sync();
}

bool enabled() { return g.enabled.load(std::memory_order_relaxed); }

Snapshot snapshot() {
  Snapshot s;
  ensure_day(local_day());
  s.left_clicks = g.counts[kLeft].load(std::memory_order_relaxed);
  s.right_clicks = g.counts[kRight].load(std::memory_order_relaxed);
  s.middle_clicks = g.counts[kMiddle].load(std::memory_order_relaxed);
  s.x1_clicks = g.counts[kX1].load(std::memory_order_relaxed);
  s.x2_clicks = g.counts[kX2].load(std::memory_order_relaxed);
  s.scrolls = g.counts[kScroll].load(std::memory_order_relaxed);
  s.distance_px = g.distance_px.load(std::memory_order_relaxed);
  s.day = g.day.load(std::memory_order_relaxed);
  return s;
}

void reset_day() {
  std::lock_guard<std::mutex> lock(g.reset_mutex);
  for (auto& c : g.counts) c.store(0, std::memory_order_relaxed);
  g.distance_px.store(0.0, std::memory_order_relaxed);
  g.day.store(local_day(), std::memory_order_relaxed);
}

void restore_day(int day, const Snapshot& saved) {
  if (day <= 0) return;
  const int today = local_day();
  if (day != today) return;  // 只恢复今天：昨天的基数不该算进今天
  std::lock_guard<std::mutex> lock(g.reset_mutex);
  g.counts[kLeft].store(saved.left_clicks, std::memory_order_relaxed);
  g.counts[kRight].store(saved.right_clicks, std::memory_order_relaxed);
  g.counts[kMiddle].store(saved.middle_clicks, std::memory_order_relaxed);
  g.counts[kX1].store(saved.x1_clicks, std::memory_order_relaxed);
  g.counts[kX2].store(saved.x2_clicks, std::memory_order_relaxed);
  g.counts[kScroll].store(saved.scrolls, std::memory_order_relaxed);
  g.distance_px.store(saved.distance_px > 0.0 ? saved.distance_px : 0.0,
                      std::memory_order_relaxed);
  g.day.store(today, std::memory_order_relaxed);
}

}  // namespace mouse_count
