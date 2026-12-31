// 键盘按键计数实现（钩子线程 + 原子计数）。契约与踩坑见 keyboard_count.h 头部注释。
#include "keyboard_count.h"

#include <atomic>
#include <mutex>
#include <stop_token>
#include <thread>

#include <windows.h>

#include "keyboard_heat_math.h"

namespace keyboard_count {
namespace {

// 钩子线程自有消息（与主窗口那套无关，因此不复用 gui/ui_ids.h 的号段）。
constexpr UINT kMsgSync = WM_APP + 0x81;
constexpr UINT kMsgQuit = WM_APP + 0x82;

struct CounterState {
  // ── 计数与日期（钩子线程写；快照从 UI 线程读 → 全用原子量）──
  std::array<std::atomic<std::uint32_t>, 256> counts{};
  // 当日各小时按键数（3.43.x，下标 = 本地小时 0..23）：今日档折线用。
  std::array<std::atomic<std::uint32_t>, keyboard_heat::kHourCount> hourly{};
  // 「总数里没有逐键分布的那一部分」：只在启动恢复一份没有 keyMap 的旧记录时非零
  // （见 restore_day）。总数按 base_total + Σcounts 算，热力图只反映能归因的桶。
  std::atomic<std::uint64_t> base_total{0};
  std::atomic<int> day{0};  // 当前计数所属本地日期（YYYYMMDD，0 = 尚未初始化）

  // ── 本地时间缓存（1 秒节流：热路径不每次都调 GetLocalTime）──
  // 日期与小时**一起**更新，不会出现「日期还是昨天、小时已经是今天」的撕裂值。
  // 只有钩子线程刷新；改写 g.day 的路径（ensure_day 的清零 / restore_day / reset_day）
  // 会把 cached_day 置 0 让它立刻失效 —— 否则旧缓存会把刚恢复的今日数据当成昨天的清掉。
  std::atomic<int> cached_day{0};
  std::atomic<int> cached_hour{0};
  std::atomic<std::uint64_t> cached_tick{0};

  // 跨天清零是「一天一次」的低频动作，用一把互斥量把 256 个桶的清零串行化，
  // 避免回调与快照两条线程同时清理。热路径（自增）不取这把锁。
  std::mutex reset_mutex;

  // ── 开关（任意线程写，钩子线程 relaxed 读）──
  std::atomic<bool> enabled{false};

  // ── 线程与句柄。**只有钩子线程碰 HHOOK 与 down[]**，因此不需要原子量；
  //    需要跨线程读的「是否已挂载」用 published_installed 发布出去。──
  std::atomic<DWORD> thread_id{0};
  std::atomic<bool> thread_running{false};
  HHOOK hook = nullptr;
  std::atomic<bool> published_installed{false};

  // 各 VK 当前是否处于按下态（自动重复去重用）：只有钩子线程读写。
  std::array<bool, 256> down{};

  // 声明在全部共享状态之后：静态析构时 jthread 会先于它访问的状态销毁。
  std::jthread thread;
};

CounterState g;

// 当前本地日期（YYYYMMDD）。GetLocalTime 是极轻的读取，放在回调里可接受。
int local_day() {
  SYSTEMTIME st;
  ::GetLocalTime(&st);
  return keyboard_heat::encode_day(st.wYear, st.wMonth, st.wDay);
}

// 作废本地时间缓存：下次钩子回调会重新读一次 GetLocalTime。任何改写 g.day 的路径都要调它。
void invalidate_time_cache() {
  g.cached_day.store(0, std::memory_order_relaxed);
  g.cached_tick.store(0, std::memory_order_relaxed);
}

// 取「本地日期 + 小时」（1 秒节流，热路径不每次都调 GetLocalTime）。
// 返回值最多旧 1 秒 —— 跨小时 / 跨天靠缓存到期后的刷新覆盖（日期与小时一起更新）。
void cached_local_time(int* day, int* hour) {
  const std::uint64_t now = ::GetTickCount64();
  const int cached = g.cached_day.load(std::memory_order_relaxed);
  if (cached != 0 && now - g.cached_tick.load(std::memory_order_relaxed) < 1000) {
    *day = cached;
    *hour = g.cached_hour.load(std::memory_order_relaxed);
    return;
  }
  SYSTEMTIME st;
  ::GetLocalTime(&st);
  const int d = keyboard_heat::encode_day(st.wYear, st.wMonth, st.wDay);
  const int h = static_cast<int>(st.wHour);
  g.cached_day.store(d, std::memory_order_relaxed);
  g.cached_hour.store(h, std::memory_order_relaxed);
  g.cached_tick.store(now, std::memory_order_relaxed);
  *day = d;
  *hour = h;
}

// 若已跨天则清零并更新日期。首次（day == 0）只初始化不清零。任意线程可调。
void ensure_day(int today) {
  if (g.day.load(std::memory_order_relaxed) == today) return;
  std::lock_guard<std::mutex> lock(g.reset_mutex);
  const int stored = g.day.load(std::memory_order_relaxed);
  if (stored == today) return;
  if (keyboard_heat::should_clear_for_new_day(stored, today)) {
    for (int i = 0; i < keyboard_heat::kVkCount; ++i) {
      g.counts[i].store(0, std::memory_order_relaxed);
    }
    // 跨天清零同步覆盖小时桶：留着昨天的小时分布会让今日档折线一整天都挂着昨天的峰。
    for (int h = 0; h < keyboard_heat::kHourCount; ++h) {
      g.hourly[h].store(0, std::memory_order_relaxed);
    }
    g.base_total.store(0, std::memory_order_relaxed);
  }
  g.day.store(today, std::memory_order_relaxed);
  // 日期变了：作废时间缓存，让下一次按键重新读钟（否则钩子线程可能拿着旧日期把刚清零的
  // 一天又算回昨天）。
  invalidate_time_cache();
}

// ── 钩子回调（热路径，必须在毫秒级返回；只数、永远放行）──

LRESULT CALLBACK keyboard_hook_proc(int code, WPARAM wparam, LPARAM lparam) {
  if (code >= 0) {
    const bool is_down = (wparam == WM_KEYDOWN || wparam == WM_SYSKEYDOWN);
    const bool is_up = (wparam == WM_KEYUP || wparam == WM_SYSKEYUP);
    if (is_down || is_up) {
      const auto* kb = reinterpret_cast<KBDLLHOOKSTRUCT*>(lparam);
      const int vk = static_cast<int>(kb->vkCode);
      if (vk >= 0 && vk < keyboard_heat::kVkCount) {
        if (is_down) {
          // down[vk] 已为 true 说明是自动重复（按住不放），跳过不重复计数。
          if (!g.down[vk]) {
            g.down[vk] = true;
            // 日期与小时来自 1 秒节流的缓存（热路径不调 GetLocalTime）。
            int day = 0;
            int hour = 0;
            cached_local_time(&day, &hour);
            ensure_day(day);
            g.counts[vk].fetch_add(1, std::memory_order_relaxed);
            g.hourly[static_cast<std::size_t>(keyboard_heat::hour_slot(hour))].fetch_add(
                1, std::memory_order_relaxed);
          }
        } else {
          g.down[vk] = false;
        }
      }
    }
  }
  // 永远放行：本模块只统计，不改变任何按键行为。
  return CallNextHookEx(nullptr, code, wparam, lparam);
}

bool install_hook() {
  if (g.hook != nullptr) return true;
  g.hook = ::SetWindowsHookExW(WH_KEYBOARD_LL, keyboard_hook_proc,
                               ::GetModuleHandleW(nullptr), 0);
  g.published_installed.store(g.hook != nullptr, std::memory_order_relaxed);
  return g.hook != nullptr;
}

void uninstall_hook() {
  if (g.hook != nullptr) {
    ::UnhookWindowsHookEx(g.hook);
    g.hook = nullptr;
  }
  g.published_installed.store(false, std::memory_order_relaxed);
  // 卸钩即清账：绝不让「上一次的按住状态」漏到下一次装钩里（否则那个键要再按一次才算数）。
  g.down.fill(false);
}

// 按当前开关差量装 / 卸钩（只在钩子线程上调用，UnhookWindowsHookEx 才语义干净）。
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
  // 线程起来先按当前开关同步一次：set_enabled 可能在 start 之前就被调用（配置加载更早）。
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
  // 先卸钩再退出线程。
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
  g.thread = std::jthread([ready](std::stop_token stop_token) {
    hook_thread_main(ready, stop_token);
  });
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
  const int today = local_day();
  ensure_day(today);
  std::uint64_t total = 0;
  for (int i = 0; i < keyboard_heat::kVkCount; ++i) {
    const std::uint32_t v = g.counts[i].load(std::memory_order_relaxed);
    s.counts[i] = v;
    total += v;
  }
  for (int h = 0; h < keyboard_heat::kHourCount; ++h) {
    s.hourly[static_cast<std::size_t>(h)] = g.hourly[h].load(std::memory_order_relaxed);
  }
  s.day = g.day.load(std::memory_order_relaxed);
  s.total = total + g.base_total.load(std::memory_order_relaxed);
  return s;
}

void reset_day() {
  std::lock_guard<std::mutex> lock(g.reset_mutex);
  for (int i = 0; i < keyboard_heat::kVkCount; ++i) {
    g.counts[i].store(0, std::memory_order_relaxed);
  }
  for (int h = 0; h < keyboard_heat::kHourCount; ++h) {
    g.hourly[h].store(0, std::memory_order_relaxed);
  }
  g.base_total.store(0, std::memory_order_relaxed);
  g.day.store(local_day(), std::memory_order_relaxed);
  invalidate_time_cache();
}

void restore_day(int day, const std::array<std::uint32_t, 256>& counts,
                 std::uint64_t keys_total,
                 const std::array<std::uint32_t, keyboard_heat::kHourCount>& hourly) {
  if (day <= 0) return;
  const int today = local_day();
  if (day != today) return;  // 只恢复今天：昨天的数据不该算进今天
  std::lock_guard<std::mutex> lock(g.reset_mutex);
  std::uint64_t sum = 0;
  for (int i = 0; i < keyboard_heat::kVkCount; ++i) {
    const std::uint32_t v = counts[static_cast<std::size_t>(i)];
    g.counts[i].store(v, std::memory_order_relaxed);
    sum += v;
  }
  // 分小时计数按绝对值写回：重启后今日档折线接着上次画，不会把同一批按键再算一遍。
  for (int h = 0; h < keyboard_heat::kHourCount; ++h) {
    g.hourly[h].store(hourly[static_cast<std::size_t>(h)], std::memory_order_relaxed);
  }
  g.base_total.store(keys_total > sum ? keys_total - sum : 0, std::memory_order_relaxed);
  g.day.store(today, std::memory_order_relaxed);
  // 刚把「今天」的基数写成绝对值：作废时间缓存，避免钩子线程拿着更旧的日期把它清零。
  invalidate_time_cache();
}

}  // namespace keyboard_count
