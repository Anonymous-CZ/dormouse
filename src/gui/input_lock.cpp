// 「临时禁用鼠标 / 键盘」的钩子线程实现（钩子线程 + 原子生效值），
// 契约与能力边界见 input_lock.h 头部注释。
#include "gui/input_lock.h"

#include <atomic>
#include <mutex>
#include <stop_token>
#include <thread>

#include "gui/input_lock_math.h"
#include "power.h"

namespace gui::input_lock {
namespace {

// 钩子线程自有消息（与主窗口那套无关，因此也不复用 ui_ids.h 的号段）。
constexpr UINT kMsgSync = WM_APP + 0x71;
constexpr UINT kMsgQuit = WM_APP + 0x72;

// 生效掩码的位。整个热路径只读这一个 uint32（见头注释第 3 条）。
constexpr uint32_t kBitMouse = 1u << 0;
constexpr uint32_t kBitKeyboard = 1u << 1;

// 装钩失败的码 → 文案。失败必须能被用户看见：低级钩子会被安全软件、
// 别的低级钩子占用、桌面会话切换挡住，而「开关显示开着但没生效」是最糟的失败形态。
const char* hook_error_text(DWORD code) {
  switch (code) {
    case ERROR_NOT_ENOUGH_MEMORY:
      return "系统内存不足";
    case ERROR_INVALID_WINDOW_HANDLE:
      return "桌面会话已切换";
    case ERROR_HOOK_NEEDS_HMOD:
      return "钩子模块不可用";
    case 0:
      return "未知原因";
    default:
      return "系统拒绝安装低级输入钩子（可能有安全软件拦截）";
  }
}

struct LockState {
  // ── 生效值（UI / 云端线程写，钩子线程 relaxed 读）──
  // mask 是「要挡哪些设备」的唯一真值；deadline_tick / until_epoch 只在 mask 非 0 时有意义。
  std::atomic<uint32_t> mask{0};
  std::atomic<uint64_t> deadline_tick{0};  // GetTickCount64 口径（单调钟，判到期用）
  std::atomic<int64_t> until_epoch{0};     // epoch 毫秒（对外回显，网页端据此画倒计时）

  // ── 线程与句柄。**只有钩子线程碰 HHOOK**，因此不需要原子量；
  //    需要跨线程读的「是否已挂载」用 published_* 发布出去。
  std::atomic<DWORD> thread_id{0};
  std::atomic<bool> thread_running{false};
  HHOOK mouse_hook = nullptr;
  HHOOK keyboard_hook = nullptr;
  std::atomic<bool> published_mouse_installed{false};
  std::atomic<bool> published_keyboard_installed{false};

  // 修饰键 / U 的按下状态：**只有钩子线程读写**（与上面两个 HHOOK 同一归属），
  // 因此不用原子量。判据见 input_lock_math::emergency_unlock_event（3.21.1 修）。
  uint32_t mods_down = 0;
  bool key_u_down = false;

  // 回投窗口（start() 写入，钩子线程只读）。
  std::atomic<HWND> hwnd{nullptr};
  std::atomic<UINT> msg_unlock{0};
  std::atomic<UINT> msg_status{0};

  // 装钩失败原因。钩子线程写、UI 线程读 → 需要锁（低频，不在热路径上）。
  std::mutex error_mutex;
  std::string last_error;

  // 声明在全部共享状态之后：静态析构时 jthread 会先于它访问的状态销毁。
  std::jthread thread;
};

LockState g;

void set_last_error(DWORD code) {
  std::lock_guard<std::mutex> lock(g.error_mutex);
  g.last_error = hook_error_text(code);
}

void clear_last_error() {
  std::lock_guard<std::mutex> lock(g.error_mutex);
  g.last_error.clear();
}

// 装钩那一刻的修饰键物理状态，用来给「自行记账」起一个合理初值。
//
// **只在装钩时用一次，绝不在回调里用来判定**（3.21.1 的缺陷就在这儿）：钩子会吞掉每一个
// 按键，实测吞键后异步键状态与手指不同步，于是回调里 `GetAsyncKeyState(VK_CONTROL)` 可能
// 恒为 0，三键按住也读不到 —— 组合永远不命中，而界面上完全看不出「按了没反应」。
// 装钩这一刻还没开始吞键，因此这次采样是可信的；之后一切以回调自己的记账为准
// （见 input_lock_math::apply_modifier_event）。
uint32_t seed_mods() {
  uint32_t mods = 0;
  if (GetAsyncKeyState(VK_CONTROL) & 0x8000) mods |= input_lock_math::kModCtrl;
  if (GetAsyncKeyState(VK_MENU) & 0x8000) mods |= input_lock_math::kModAlt;
  if (GetAsyncKeyState(VK_SHIFT) & 0x8000) mods |= input_lock_math::kModShift;
  return mods;
}

// 注意用 kVkEmergency 而不是 VK_U：winuser.h 只定义 0x41..0x5A 的字母码，**没有** VK_U
// 这类标识符（写了会 C2065）。组合主键的单一真源在 input_lock_math 里。
bool seed_key_u_down() {
  return (GetAsyncKeyState(input_lock_math::kVkEmergency) & 0x8000) != 0;
}

// 向 UI 线程投递「紧急解锁被按下」。窗口销毁后 PostMessage 返回 FALSE 且不触碰任何对象，
// 因此这里不缓存 HWND 的裸副本过夜。
void post_unlock() {
  const HWND hwnd = g.hwnd.load(std::memory_order_relaxed);
  if (hwnd == nullptr) return;
  const UINT msg = g.msg_unlock.load(std::memory_order_relaxed);
  if (msg == 0) return;
  PostMessageW(hwnd, msg, 0, 0);
}

// 装 / 卸钩结果通知 UI 线程（失败时由 UI 线程弹 Toast 并把开关弹回去）。
void post_status() {
  const HWND hwnd = g.hwnd.load(std::memory_order_relaxed);
  if (hwnd == nullptr) return;
  const UINT msg = g.msg_status.load(std::memory_order_relaxed);
  if (msg == 0) return;
  PostMessageW(hwnd, msg, 0, 0);
}

// ── 钩子回调（热路径，必须在毫秒级返回）──

LRESULT CALLBACK mouse_hook_proc(int code, WPARAM wparam, LPARAM lparam) {
  if (code < 0) return CallNextHookEx(nullptr, code, wparam, lparam);
  if ((g.mask.load(std::memory_order_relaxed) & kBitMouse) == 0) {
    return CallNextHookEx(nullptr, code, wparam, lparam);
  }
  const auto* info = reinterpret_cast<const MSLLHOOKSTRUCT*>(lparam);
  if (info == nullptr) return CallNextHookEx(nullptr, code, wparam, lparam);
  // 注入输入一律放行：远程控制软件、触控笔 / 触摸 promote 出来的鼠标事件都带这一位。
  // 不放行的话，「配合远程控制」的功能会把远程操作本身挡死（见头注释第 1 条）。
  if ((info->flags & LLMHF_INJECTED) != 0) {
    return CallNextHookEx(nullptr, code, wparam, lparam);
  }
  // 全部鼠标消息一并吞掉（移动 / 按键 / 滚轮 / 横向滚轮）：只挡按键的话光标还能拖东西、
  // 还能靠拖拽改变窗口，等于没锁。
  return 1;
}

LRESULT CALLBACK keyboard_hook_proc(int code, WPARAM wparam, LPARAM lparam) {
  if (code < 0) return CallNextHookEx(nullptr, code, wparam, lparam);
  if ((g.mask.load(std::memory_order_relaxed) & kBitKeyboard) == 0) {
    return CallNextHookEx(nullptr, code, wparam, lparam);
  }
  const auto* info = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lparam);
  if (info == nullptr) return CallNextHookEx(nullptr, code, wparam, lparam);

  const UINT msg = static_cast<UINT>(wparam);
  const bool down = (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN);
  const int vk = static_cast<int>(info->vkCode);

  // 1) 先记账：把这一次按键并进「修饰键 / U 是否按着」。
  //    钩子在链上拿到**每一个**物理按键（含被本回调吞掉的那些），因此这份状态与手指
  //    严格同步 —— 这是 3.21.1 之前靠 GetAsyncKeyState 现采做不到的（见 seed_mods 注释）。
  g.mods_down = input_lock_math::apply_modifier_event(g.mods_down, vk, down);
  if (vk == input_lock_math::kVkEmergency) g.key_u_down = down;

  // 2) 紧急解锁判定。**必须排在 injected 放行之前**：部分键盘驱动 / 远程桌面 / 输入法
  //    会把物理按键标记成 LLKHF_INJECTED，排在其后就会「按了没反应」。
  //    放行方向也安全：解锁只是恢复输入，注入端能解锁是好事，不是漏洞。
  if (input_lock_math::emergency_unlock_event(vk, down, g.mods_down, g.key_u_down)) {
    post_unlock();
    return 1;  // 吞掉这一下：锁着的键盘本来就不该把字符打出去
  }

  // 3) 注入输入放行（远程控制软件、触控 / 虚拟键盘都带这一位），其余一律吞掉。
  if ((info->flags & LLKHF_INJECTED) != 0) {
    return CallNextHookEx(nullptr, code, wparam, lparam);
  }
  return 1;
}

// ── 钩子线程 ──

// 按当前生效掩码**差量**装 / 卸钩。只在钩子线程上调用，因此两个 HHOOK 无需加锁。
void sync_hooks() {
  const uint32_t mask = g.mask.load(std::memory_order_relaxed);
  const bool want_mouse = (mask & kBitMouse) != 0;
  const bool want_keyboard = (mask & kBitKeyboard) != 0;

  if (want_mouse && g.mouse_hook == nullptr) {
    SetLastError(0);
    g.mouse_hook = SetWindowsHookExW(WH_MOUSE_LL, mouse_hook_proc, GetModuleHandleW(nullptr), 0);
    if (g.mouse_hook == nullptr) {
      set_last_error(GetLastError());
    } else {
      clear_last_error();
    }
  } else if (!want_mouse && g.mouse_hook != nullptr) {
    UnhookWindowsHookEx(g.mouse_hook);
    g.mouse_hook = nullptr;
  }

  if (want_keyboard && g.keyboard_hook == nullptr) {
    // 装钩**之前**采样一次物理状态：这一刻还没开始吞键，异步键状态是可信的；
    // 装好之后就完全以回调自己的记账为准（吞键会让 GetAsyncKeyState 失真，见 seed_mods）。
    g.mods_down = seed_mods();
    g.key_u_down = seed_key_u_down();
    SetLastError(0);
    g.keyboard_hook =
        SetWindowsHookExW(WH_KEYBOARD_LL, keyboard_hook_proc, GetModuleHandleW(nullptr), 0);
    if (g.keyboard_hook == nullptr) {
      set_last_error(GetLastError());
      g.mods_down = 0;
      g.key_u_down = false;
    } else {
      clear_last_error();
    }
  } else if (!want_keyboard && g.keyboard_hook != nullptr) {
    UnhookWindowsHookEx(g.keyboard_hook);
    g.keyboard_hook = nullptr;
    // 卸钩即清账：留着旧的按下状态会让下一次禁用的头一下按键就误解锁
    // （例：上次解锁时 U 还按着，本次一装钩就命中）。
    g.mods_down = 0;
    g.key_u_down = false;
  }

  g.published_mouse_installed.store(g.mouse_hook != nullptr, std::memory_order_relaxed);
  g.published_keyboard_installed.store(g.keyboard_hook != nullptr, std::memory_order_relaxed);
  post_status();
}

void uninstall_all() {
  if (g.mouse_hook != nullptr) {
    UnhookWindowsHookEx(g.mouse_hook);
    g.mouse_hook = nullptr;
  }
  if (g.keyboard_hook != nullptr) {
    UnhookWindowsHookEx(g.keyboard_hook);
    g.keyboard_hook = nullptr;
  }
  g.published_mouse_installed.store(false, std::memory_order_relaxed);
  g.published_keyboard_installed.store(false, std::memory_order_relaxed);
  // 同上：卸钩即清账，绝不让「上一次的按住状态」漏到下一次禁用里。
  g.mods_down = 0;
  g.key_u_down = false;
}

void hook_thread_main(HANDLE ready, std::stop_token stop_token) {
  g.thread_id.store(::GetCurrentThreadId(), std::memory_order_relaxed);
  // stop_token -> 钩子线程消息循环的退出消息。request_stop() 同步触发这里；
  // 若请求早在回调注册前就已发出，stop_callback 构造时也会立刻执行同一条投递。
  std::stop_callback quit_on_stop(stop_token, [] {
    const DWORD tid = g.thread_id.load(std::memory_order_relaxed);
    if (tid != 0) PostThreadMessageW(tid, kMsgQuit, 0, 0);
  });
  // 线程起来先按当前掩码同步一次：apply() 可能在 start() 之前就被调用
  //（云端指令比建窗早、或测试路径），那时只写了原子量，钩子还没人装。
  sync_hooks();
  // 通知 start() 可以返回了（thread_id 已发布、首次同步已做完）。
  // 不等这一步的话，stop() 可能在 thread_id 还是 0 时 PostThreadMessage 失败 → join 永久阻塞。
  if (ready != nullptr) SetEvent(ready);

  MSG msg;
  while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
    if (msg.message == kMsgSync) {
      sync_hooks();
      continue;
    }
    if (msg.message == kMsgQuit) break;
    // 低级钩子的回调就是这样被触发的：GetMessage 取走那条内部消息时系统先调我们的回调。
    // 原样 DispatchMessage 是安全的（hwnd 为空，无窗口会收到）。
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
  // 先卸钩再退出线程：UnhookWindowsHookEx 必须在装它的线程上调用才语义干净。
  uninstall_all();
  g.thread_id.store(0, std::memory_order_relaxed);
  g.thread_running.store(false, std::memory_order_relaxed);
}

// 请求钩子线程按生效值重新同步。线程没起来时静默返回（它起来时会自己同步一次）。
void request_sync() {
  const DWORD tid = g.thread_id.load(std::memory_order_relaxed);
  if (tid == 0) return;
  PostThreadMessageW(tid, kMsgSync, 0, 0);
}

}  // namespace

void start(HWND hwnd, UINT msg_unlock, UINT msg_status) {
  g.hwnd.store(hwnd, std::memory_order_relaxed);
  g.msg_unlock.store(msg_unlock, std::memory_order_relaxed);
  g.msg_status.store(msg_status, std::memory_order_relaxed);
  if (g.thread_running.load(std::memory_order_relaxed)) return;  // 幂等：只更新句柄
  g.thread_running.store(true, std::memory_order_relaxed);

  // 用事件等 thread_id 发布，而不是 Sleep 轮询：stop() 依赖 thread_id 一定能拿到，
  // 否则 PostThreadMessage 会失败并把 join 拖成永久阻塞。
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
  // 先解除锁定再收线程：即便线程卡在消息循环里，系统的钩子链上也不会留下「还在挡」的钩子。
  release();
  if (g.thread.joinable()) {
    g.thread.request_stop();  // stop_callback 向线程消息队列投递 kMsgQuit
    const DWORD tid = g.thread_id.load(std::memory_order_relaxed);
    if (tid != 0) PostThreadMessageW(tid, kMsgQuit, 0, 0);
    g.thread.join();
  }
  // 线程没起来（或已退出）时钩子也可能还挂着：这里补一次卸，确保不活过调用方。
  uninstall_all();
  g.thread_running.store(false, std::memory_order_relaxed);
}

bool running() { return g.thread_running.load(std::memory_order_relaxed); }

void apply(bool mouse, bool keyboard, int minutes) {
  if (!mouse && !keyboard) {
    release();
    return;
  }
  const int64_t duration_ms = input_lock_math::minutes_to_ms(minutes);
  // 先写截止时刻、再写掩码：反过来的话，钩子可能已经开始挡输入，
  // 而 state() 这时读到的 remain_ms 还是 0 —— UI 那一拍会立刻把它当成「已到期」解除掉。
  g.deadline_tick.store(GetTickCount64() + static_cast<uint64_t>(duration_ms),
                        std::memory_order_relaxed);
  g.until_epoch.store(power::now_epoch_ms() + duration_ms, std::memory_order_relaxed);
  g.mask.store((mouse ? kBitMouse : 0u) | (keyboard ? kBitKeyboard : 0u),
               std::memory_order_relaxed);
  request_sync();
}

void set_devices(bool mouse, bool keyboard) {
  if (!mouse && !keyboard) {
    release();
    return;
  }
  g.mask.store((mouse ? kBitMouse : 0u) | (keyboard ? kBitKeyboard : 0u),
               std::memory_order_relaxed);
  request_sync();
}

void release() {
  g.deadline_tick.store(0, std::memory_order_relaxed);
  g.until_epoch.store(0, std::memory_order_relaxed);
  g.mask.store(0, std::memory_order_relaxed);
  // 无条件请求一次同步：即使掩码本来就是 0，也可能有「已请求但没装上」的残留需要收掉。
  request_sync();
}

State state() {
  State s;
  const uint32_t mask = g.mask.load(std::memory_order_relaxed);
  s.mouse = (mask & kBitMouse) != 0;
  s.keyboard = (mask & kBitKeyboard) != 0;
  if (!s.mouse && !s.keyboard) return s;  // 未禁用：截止时刻对外一律报 0

  s.until_epoch_ms = g.until_epoch.load(std::memory_order_relaxed);
  const uint64_t deadline = g.deadline_tick.load(std::memory_order_relaxed);
  const uint64_t now = GetTickCount64();
  s.remain_ms = deadline > now ? static_cast<int64_t>(deadline - now) : 0;
  return s;
}

bool mouse_hook_installed() {
  return g.published_mouse_installed.load(std::memory_order_relaxed);
}

bool keyboard_hook_installed() {
  return g.published_keyboard_installed.load(std::memory_order_relaxed);
}

std::string last_error() {
  std::lock_guard<std::mutex> lock(g.error_mutex);
  return g.last_error;
}

}  // namespace gui::input_lock
