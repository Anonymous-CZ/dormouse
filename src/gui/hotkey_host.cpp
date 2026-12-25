// 全局热键后台执行器实现（钩子线程 + 原子生效值），契约见 hotkey_host.h 头部注释。
#include "gui/hotkey_host.h"

#include <algorithm>
#include <array>
#include <atomic>  // 显式包含：MSVC 由别的头间接带入，MinGW 不带（不能靠运气）
#include <cstdio>
#include <mutex>
#include <stop_token>
#include <thread>
#include <vector>

#include "gui/debug_log.h"
#include "gui/async_log_queue.h"

namespace gui::hotkey_host {
namespace {

namespace hm = hotkey_math;

// 仅键盘钩子安装期间运行；回调只尝试入队，文件路径解析、日志锁与写盘都在 worker。
debug_log::AsyncWriter g_diagnostic_log([](const std::wstring& file_name, const std::string& record) {
  debug_log::append_record_to_path(config_store::data_file_path(file_name.c_str()), record);
});

// 与 hotkey_math 自带的 VK 常量对拍。两份定义一旦漂移，表现是「用户按下Alt 录不进、
// 设置页却显示 Alt」，从界面上几乎看不出 —— 所以在唯一同时用到两者的翻译单元里钉死。
static_assert(hm::kVkControl == VK_CONTROL, "VK_CONTROL");
static_assert(hm::kVkMenu == VK_MENU, "VK_MENU");
static_assert(hm::kVkShift == VK_SHIFT, "VK_SHIFT");
static_assert(hm::kVkLWin == VK_LWIN, "VK_LWIN");
static_assert(hm::kVkRWin == VK_RWIN, "VK_RWIN");

// 钩子线程自有消息（与主窗口那套无关，因此也不复用 ui_ids.h 的号段）。
// 必须是 WM_APP 以上的私有消息，否则会和别处的窗口消息撞。
constexpr UINT kMsgHookSync = WM_APP + 0x51;
constexpr UINT kMsgHookQuit = WM_APP + 0x52;

// 装 / 卸钩可能失败（低级钩子被别的进程占用、安全软件拦截、桌面会话切换…）。
// 用一个码 → 文案的表，失败时把 GetLastError 一起带上，否则用户只看到「没反应」。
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

struct HotkeyState {
  // ── 生效值（UI 线程写 / 钩子线程读，relaxed 足够：这里要的是「读到一条完整且自洽的
  //    配置」，不是「读到最新一条」—— 落后一帧的绑定只影响下一次按键，不存在中间态）。
  std::atomic<bool> enabled{hm::kDefaultEnabled};
  std::atomic<int> step_percent{hm::kDefaultStepPercent};
  std::atomic<uint32_t> packed[hm::kActionCount];

  // 录制期间让键盘钩子透明（见 hotkey_host.h 的 set_capture_active）。
  std::atomic<bool> capture{false};

  // 键盘钩子吞掉按下时记住它，配套把「抬起」也吞掉：只吞按下会让目标程序收到一个
  // 无主的 KeyUp（有的游戏 / IME 会因此认为按键卡住）。编码：低 16 位 vk、高 16 位 mods。
  std::atomic<uint32_t> swallowed_key{0};

  // ── 修饰键自记账（3.23.3）──
  // 为什么要有这份状态：`GetAsyncKeyState` **受 UIPI 限制** —— 前台窗口属于更高完整性级别
  // （任务管理器、以管理员身份运行的 cmd / 终端、任何提权程序）时，低完整性进程调用它
  // 恒返回 0。于是「Ctrl+Alt+A」在那些窗口上永远匹配不上，表现就是「截图快捷键不生效」。
  // 低级键盘钩子本身不受 UIPI 影响（它只监视、不跨进程发消息），所以改为从钩子事件里
  // 自己累计修饰键状态，并在采不到值时退回这份状态。
  std::atomic<uint8_t> live_mods{0};
  // 最后一次修饰键事件的时间：用来给「漏掉抬起事件」的残留状态做自愈（见 current_mods）。
  std::atomic<int64_t> live_mods_ms{0};
  // 最后一次成功投递动作的时间（毫秒，GetTickCount64）。用于抑制长按产生的自动重复。
  std::atomic<int64_t> last_post_ms{0};
  // 诊断日志闸门（3.40.10）：只在按到「已配置热键的主键」时记一行，长按自动重复只记
  // 第一次。仅钩子线程读写，不需要原子量。
  std::array<bool, 256> diagnostic_key_down{};

  // ── 线程与句柄。**只有钩子线程碰 HHOOK**，因此它们不需要原子量也不需要锁；
  //    需要跨线程读的「是否已挂载」用下面两个 published_* 原子量发布出去。
  std::atomic<DWORD> thread_id{0};
  std::atomic<bool> thread_running{false};
  HHOOK mouse_hook = nullptr;
  HHOOK keyboard_hook = nullptr;
  std::atomic<bool> published_mouse_installed{false};
  std::atomic<bool> published_keyboard_installed{false};

  // 回投窗口（由 start() 写入，钩子线程只读）。
  std::atomic<HWND> hwnd{nullptr};
  std::atomic<UINT> msg_hotkey{0};
  std::atomic<UINT> msg_status{0};

  // 装钩失败原因。钩子线程写、UI 线程读 → 需要锁（低频，不在热路径上）。
  std::mutex error_mutex;
  std::string last_error;
  DWORD last_error_code = 0;

  // 声明在全部共享状态之后：静态析构时 jthread 会先于它访问的状态销毁。
  std::jthread thread;
};

HotkeyState g;

// 当前生效值：enabled + 是否需要鼠标钩子 / 键盘钩子。
// 注意「需要键盘钩子」与「用户开了开关」是两件事：只用滚轮时开关开着但**不必**装键盘钩子
//（键盘钩子比鼠标钩子贵得多 —— 每次按键、每次 IME 候选都要过，不能无条件装）。
struct DesiredHooks {
  bool mouse = false;
  bool keyboard = false;
};

DesiredHooks read_desired() {
  DesiredHooks d;
  if (!g.enabled.load(std::memory_order_relaxed)) return d;
  for (int i = 0; i < hm::kActionCount; ++i) {
    const hm::Trigger t = hm::unpack(g.packed[i].load(std::memory_order_relaxed)).trigger;
    if (t == hm::Trigger::WheelUp || t == hm::Trigger::WheelDown) {
      d.mouse = true;
    } else if (t == hm::Trigger::Key) {
      d.keyboard = true;
    }
  }
  return d;
}

// 采样当前按住的修饰键。四次 GetAsyncKeyState —— 它读的是物理/逻辑按键状态，不经消息队列，
// 因此在低级钩子回调里是可靠的（回调运行时按键状态已被系统更新）。
uint8_t sample_mods_impl() {
  uint8_t mods = 0;
  if (GetAsyncKeyState(VK_CONTROL) & 0x8000) mods |= hm::kModCtrl;
  if (GetAsyncKeyState(VK_MENU) & 0x8000) mods |= hm::kModAlt;
  if (GetAsyncKeyState(VK_SHIFT) & 0x8000) mods |= hm::kModShift;
  // 左右 Win 任一按下即算 Win（Windows 自己也是这么合并的）。
  if ((GetAsyncKeyState(VK_LWIN) & 0x8000) || (GetAsyncKeyState(VK_RWIN) & 0x8000)) {
    mods |= hm::kModWin;
  }
  return mods;
}

// 修饰键 VK → 位掩码。左右分开的 VK 与合并 VK 都要认（钩子给的是物理键码，
// LCONTROL/RCONTROL 比 VK_CONTROL 更常见）。
uint8_t mod_bit_for_vk(int vk) {
  switch (vk) {
    case VK_CONTROL:
    case VK_LCONTROL:
    case VK_RCONTROL:
      return hm::kModCtrl;
    case VK_MENU:
    case VK_LMENU:
    case VK_RMENU:
      return hm::kModAlt;
    case VK_SHIFT:
    case VK_LSHIFT:
    case VK_RSHIFT:
      return hm::kModShift;
    case VK_LWIN:
    case VK_RWIN:
      return hm::kModWin;
    default:
      return 0;
  }
}

// 前台窗口是否属于「更高完整性级别」的进程（任务管理器、以管理员运行的终端…）。
//
// 这个判断决定 `current_mods` 能不能信任自记账：**只有**在对端提权、`GetAsyncKeyState`
// 必然被 UIPI 屏蔽时，自记账才是唯一信息源；其它情况一律以采样为准。
// 结果按前台窗口缓存 500ms —— 钩子回调里不能每次按键都开进程/开令牌（那是钩子超时的经典死法）。
bool foreground_is_elevated() {
  static HWND cached_hwnd = nullptr;
  static int64_t cached_ms = 0;
  static bool cached = false;

  const HWND fg = ::GetForegroundWindow();
  const int64_t now = static_cast<int64_t>(::GetTickCount64());
  if (fg != nullptr && fg == cached_hwnd && cached_ms != 0 && now - cached_ms < 500) {
    return cached;
  }
  cached_hwnd = fg;
  cached_ms = now;

  bool elevated = false;
  DWORD pid = 0;
  if (fg != nullptr) ::GetWindowThreadProcessId(fg, &pid);
  if (pid != 0 && pid != ::GetCurrentProcessId()) {
    HANDLE proc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (proc != nullptr) {
      HANDLE token = nullptr;
      if (::OpenProcessToken(proc, TOKEN_QUERY, &token)) {
        TOKEN_ELEVATION info{};
        DWORD got = 0;
        if (::GetTokenInformation(token, TokenElevation, &info, sizeof(info), &got)) {
          elevated = info.TokenIsElevated != 0;
        }
        ::CloseHandle(token);
      }
      ::CloseHandle(proc);
    }
  }
  cached = elevated;
  return cached;
}

// 当前按住的修饰键真值。
//
// 规则（3.23.3 第二版，上一版就是「Alt 被锁住」的元凶）：
//   · 采样非 0 → 以采样为准，并把自记账校正成一致；
//   · 采样为 0 且**前台提权** → 用自记账（UIPI 让采样必然为 0，这是唯一信息源）；
//   · 采样为 0 且前台**不提权** → 说明确实没按修饰键，立刻把自记账清零。
//     上一版在最后这一支也信任自记账，于是漏掉一次抬起事件后 Alt 就永远「按着」：
//     滚轮被当成 Alt+滚轮（直接调亮度），随便按个 A 又凑成 Alt+Shift+A（莫名截图）。
// 残留自愈：自记账 30 秒内**没有变化**就视为过期（安全桌面、KVM、RDP 抢焦点会丢抬起事件）。
uint8_t current_mods() {
  const int64_t now = static_cast<int64_t>(::GetTickCount64());
  const uint8_t sampled = sample_mods_impl();
  const uint8_t live = g.live_mods.load(std::memory_order_relaxed);
  if (sampled != 0) {
    // 采样可用就以它为真值，顺手把自记账拉回一致 —— 下次采样被 UIPI 屏蔽时才有正确的底。
    if (sampled != live) {
      g.live_mods.store(sampled, std::memory_order_relaxed);
      g.live_mods_ms.store(now, std::memory_order_relaxed);
    }
    return sampled;
  }
  if (live == 0) return 0;
  if (!foreground_is_elevated()) {
    // 没有 UIPI 的借口：采样说没按，就真的没按。清零并当场返回。
    g.live_mods.store(0, std::memory_order_relaxed);
    return 0;
  }
  const int64_t changed = g.live_mods_ms.load(std::memory_order_relaxed);
  if (changed != 0 && now - changed > 30000) {
    g.live_mods.store(0, std::memory_order_relaxed);
    return 0;
  }
  return live;
}

// ── RegisterHotKey 通道（3.23.3）──
//
// 为什么键盘组合键必须走它：低级键盘钩子**收不到**「前台是提权窗口」时键入的按键
// （UIPI；AutoHotkey 在管理员窗口上失灵是同一个原因）。而 RegisterHotKey 由系统输入
// 线程直接处理，与完整性级别无关 —— 任务管理器、管理员终端在前台时照样触发。
// 附加好处：`MOD_NOREPEAT` 让长按只触发一次，把「取消后又自己截一张」从根上掐掉。
//
// 代价（写清楚，免得以后当成 bug 改回去）：
//   · 注册成功的组合键**不能再被钩子吞掉** —— 一旦吞掉，按键进不了系统输入队列，
//     WM_HOTKEY 也就不会来了。因此这类动作在钩子分支里直接跳过（见键盘回调）。
//   · 组合键被别的程序占用时 RegisterHotKey 会失败，此时**退回低级钩子**处理该动作，
//     行为与旧版一致（只是对提权窗口无效）。
constexpr int kHotkeyIdBase = 0x4000;  // 进程内唯一，且在应用可用区间 0x0000..0xBFFF

std::atomic<uint32_t> g_registered_mask{0};  // 位 i = 动作 i 已由 RegisterHotKey 接管
std::string g_register_error;                // 注册失败的真因（页面诊断用）

UINT win_mods_of(uint8_t mods) {
  UINT out = 0;
  if ((mods & hm::kModCtrl) != 0) out |= MOD_CONTROL;
  if ((mods & hm::kModAlt) != 0) out |= MOD_ALT;
  if ((mods & hm::kModShift) != 0) out |= MOD_SHIFT;
  if ((mods & hm::kModWin) != 0) out |= MOD_WIN;
  return out;
}

void unregister_keys() {
  const HWND hwnd = g.hwnd.load(std::memory_order_relaxed);
  const uint32_t mask = g_registered_mask.exchange(0, std::memory_order_relaxed);
  for (int i = 0; i < hm::kActionCount; ++i) {
    if ((mask & (1u << i)) != 0) ::UnregisterHotKey(hwnd, kHotkeyIdBase + i);
  }
}

// 按当前生效值重新注册。
//
// ⚠ **必须在 UI 线程调用**（也就是目标窗口的创建线程）。RegisterHotKey 的 hWnd 参数
// 要求「窗口属于调用线程」，从钩子线程带着 UI 线程的窗口去注册会失败；
// 而失败会静默退回低级钩子 —— 钩子又收不到提权窗口的按键，于是「任务管理器前台时热键失效」
// 一直修不掉。3.23.4 第一版就是这么错的（从 sync_hooks 里调用），这条注释是防复发用的。
void register_keys() {
  unregister_keys();
  g_register_error.clear();
  const HWND hwnd = g.hwnd.load(std::memory_order_relaxed);
  if (hwnd == nullptr || !g.enabled.load(std::memory_order_relaxed)) return;

  uint32_t mask = 0;
  for (int i = 0; i < hm::kActionCount; ++i) {
    const hm::Binding b = hm::unpack(g.packed[i].load(std::memory_order_relaxed));
    if (b.trigger != hm::Trigger::Key || !b.is_set()) continue;
    const UINT mods = win_mods_of(b.mods) | MOD_NOREPEAT;
    if (::RegisterHotKey(hwnd, kHotkeyIdBase + i, mods, static_cast<UINT>(b.key_vk))) {
      mask |= (1u << i);
    } else {
      // 记下是谁没注册上（多半是被别的程序占了）。这条会显示在截图页的热键卡下方。
      if (!g_register_error.empty()) g_register_error += "；";
      g_register_error += std::string(hm::action_label(static_cast<hm::Action>(i))) +
                          " 被其它程序占用，改用键盘钩子（对管理员窗口无效）";
    }
  }
  g_registered_mask.store(mask, std::memory_order_relaxed);

  // 把「哪条组合键、注册成功还是失败」写进日志。这一行是排查「某个程序前台时热键不生效」
  // 的第一现场：注册成功 = 走系统热键（提权窗口也有效）；失败 = 退回钩子（提权窗口无效）。
  {
    std::string line = "hotkeys reg mask=0x";
    char hex[8] = {0};
    std::snprintf(hex, sizeof(hex), "%02X", static_cast<unsigned>(mask));
    line += hex;
    for (int i = 0; i < hm::kActionCount; ++i) {
      const hm::Binding b = hm::unpack(g.packed[i].load(std::memory_order_relaxed));
      if (b.trigger != hm::Trigger::Key) continue;
      line += " a";
      line += std::to_string(i);
      line += "=";
      line += hm::binding_to_key(b);
      line += ((mask & (1u << i)) != 0) ? "(系统热键)" : "(钩子)";
    }
    if (!g_register_error.empty()) line += " err=" + g_register_error;
    debug_log::append(L"screenshot.log", line);
  }
}

// 向 UI 线程投递一次动作。窗口已销毁时 PostMessage 返回 FALSE 且不触碰任何对象，
// 因此这里**不缓存 HWND**，也无需清理。
bool post_action(int action) {
  const HWND hwnd = g.hwnd.load(std::memory_order_relaxed);
  if (!hwnd) return false;
  const UINT msg = g.msg_hotkey.load(std::memory_order_relaxed);
  if (msg == 0) return false;
  return PostMessageW(hwnd, msg, static_cast<WPARAM>(action), 0);
}

// 装钩失败时通知 UI 线程（一次性；UI 线程收到后弹 Toast 并把开关弹回去）。
void post_status_if_pending() {
  const HWND hwnd = g.hwnd.load(std::memory_order_relaxed);
  if (!hwnd) return;
  const UINT msg = g.msg_status.load(std::memory_order_relaxed);
  if (msg == 0) return;
  PostMessageW(hwnd, msg, 0, 0);
}

void set_last_error(DWORD code) {
  std::lock_guard<std::mutex> lock(g.error_mutex);
  g.last_error_code = code;
  g.last_error = hook_error_text(code);
}

// ── 钩子回调（热路径，必须在毫秒级返回）──

LRESULT CALLBACK mouse_hook_proc(int code, WPARAM wparam, LPARAM lparam) {
  // 非滚轮事件：一次整数比较就透传。整个钩子绝大多数事件都走这一支。
  if (code < 0 || static_cast<UINT>(wparam) != WM_MOUSEWHEEL) {
    return CallNextHookEx(nullptr, code, wparam, lparam);
  }
  if (!g.enabled.load(std::memory_order_relaxed)) {
    return CallNextHookEx(nullptr, code, wparam, lparam);
  }
  const auto* info = reinterpret_cast<const MSLLHOOKSTRUCT*>(lparam);
  if (info == nullptr) return CallNextHookEx(nullptr, code, wparam, lparam);
  // mouseData 的高 16 位才是滚轮增量（低 16 位是按键状态位），且增量是**有符号**的。
  // 必须走 hotkey_math::signed_wheel_delta 而不是 GET_WHEEL_DELTA_WPARAM —— 后者返回无符号
  // WORD，零扩展会把滚轮下的 -120 变成 65416（正数），于是「Alt + 滚轮下」被判成滚轮上、
  // 反而把音量调高。详见该函数的注释（含边界值）。
  const int wheel = hm::signed_wheel_delta(info->mouseData);
  if (wheel == 0) return CallNextHookEx(nullptr, code, wparam, lparam);
  // 同键盘钩子：提权窗口前台时 GetAsyncKeyState 不可用，走自记账。
  const uint8_t mods = current_mods();
  for (int i = 0; i < hm::kActionCount; ++i) {
    const hm::Binding b = hm::unpack(g.packed[i].load(std::memory_order_relaxed));
    if (!hm::matches_wheel(b, mods, wheel)) continue;
    post_action(i);
    // 必须吞掉：否则滚轮还会滚动光标下的窗口 / 列表，用户会觉得「音量动了但页面也在滚」。
    return 1;
  }
  return CallNextHookEx(nullptr, code, wparam, lparam);
}

LRESULT CALLBACK keyboard_hook_proc(int code, WPARAM wparam, LPARAM lparam) {
  if (code < 0) return CallNextHookEx(nullptr, code, wparam, lparam);
  if (g.capture.load(std::memory_order_relaxed)) {
    // 录制期间完全透明：事件必须原样到达主窗口，才可能被 WM_KEYDOWN / WM_SYSKEYDOWN 捕获。
    return CallNextHookEx(nullptr, code, wparam, lparam);
  }
  const UINT msg = static_cast<UINT>(wparam);
  // 低级键盘钩子投递的是这四个消息。**这里曾经把 WM_SYSKEYDOWN 写成了 WM_SYSKEYUP**，
  // 后果是「任何带 Alt 的组合键都不触发」：按住 Alt 时系统把 A 报成 WM_SYSKEYDOWN，
  // 事件在这一行就被丢掉，钩子根本没匹配过。而 Alt+滚轮走的是鼠标钩子，所以
  // 「音量/亮度（滚轮）能用、截图（键盘组合键）永远不生效」—— 正是用户遇到的现象。
  const bool is_down = (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN);
  const bool is_up = (msg == WM_KEYUP || msg == WM_SYSKEYUP);
  if (!is_down && !is_up) {
    return CallNextHookEx(nullptr, code, wparam, lparam);
  }
  const auto* info = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lparam);
  if (info == nullptr) return CallNextHookEx(nullptr, code, wparam, lparam);
  const int vk = static_cast<int>(info->vkCode);
  if (hm::is_modifier_vk(vk)) {
    // 修饰键：**自己记账**（3.23.3）。低级钩子能收到修饰键的每一次按下/抬起，而
    // GetAsyncKeyState 在前台是提权窗口时被 UIPI 挡掉 —— 自记账是那种场景下唯一的信息源。
    // 记账完照旧透传：修饰键必须原样送给目标程序（这里吞掉会让对方永远认为 Ctrl 没松）。
    const uint8_t bit = mod_bit_for_vk(vk);
    if (bit != 0) {
      const uint8_t before = is_down ? g.live_mods.fetch_or(bit, std::memory_order_relaxed)
                                     : g.live_mods.fetch_and(static_cast<uint8_t>(~bit),
                                                             std::memory_order_relaxed);
      // 时间戳只在**状态真的变了**时刷新：它是「过期判据」的基准，跟着每一次重复事件
      // 刷新的话，用户只要偶尔按一下 Ctrl 就永远过不了期，卡住的位会一直留着。
      if (before != g.live_mods.load(std::memory_order_relaxed)) {
        g.live_mods_ms.store(static_cast<int64_t>(::GetTickCount64()),
                             std::memory_order_relaxed);
      }
    }
    return CallNextHookEx(nullptr, code, wparam, lparam);
  }
  if (!hm::is_modifier_vk(vk)) {
    // 修饰键本身不参与主键判定：否则「按住 Ctrl」这一步就会误触发 Ctrl 绑定。
    if (is_up) {
      // 抬起：只处理「上一次确实被我们吞掉的键」（KEYUP 与 SYSKEYUP 都要认 ——
      // 带 Alt 的组合键抬起时消息是 WM_SYSKEYUP）。
      if (vk >= 0 && vk < static_cast<int>(g.diagnostic_key_down.size())) {
        g.diagnostic_key_down[static_cast<std::size_t>(vk)] = false;
      }
      const uint32_t sw = g.swallowed_key.load(std::memory_order_relaxed);
      if (sw != 0 && static_cast<int>(sw & 0xFFFFu) == vk) {
        g.swallowed_key.store(0, std::memory_order_relaxed);
        return 1;  // 配套吞掉抬起，避免目标程序收到无主的 KeyUp
      }
      return CallNextHookEx(nullptr, code, wparam, lparam);
    }
    if (!g.enabled.load(std::memory_order_relaxed)) {
      return CallNextHookEx(nullptr, code, wparam, lparam);
    }
    // current_mods 而不是 sample_mods_impl：后者在提权窗口前台时恒为 0（UIPI）。
    const uint8_t mods = current_mods();
    // 诊断日志闸门（3.40.10）：只记「已配置热键的主键」的按下，不再记录每一次带修饰键的
    // 按键（Ctrl+C / Ctrl+V…）与长按自动重复 —— 之前每条都走 debug_log::append 的整文件
    // 重写，实测一天放大到 ~300MB 磁盘写。低级钩子给的 L/R 物理修饰键码也不记。
    // 这一行保留采样值、自记账与提权判定 —— 「某个程序前台时热键不生效」卡在哪一步，
    // 看一眼就知道，不用再靠猜。
    if (mod_bit_for_vk(vk) == 0) {
      hm::Binding configured[hm::kActionCount];
      for (int i = 0; i < hm::kActionCount; ++i) {
        configured[i] = hm::unpack(g.packed[i].load(std::memory_order_relaxed));
      }
      if (vk >= 0 && vk < static_cast<int>(g.diagnostic_key_down.size()) &&
          hm::key_is_diagnostic_candidate(configured, vk) &&
          !g.diagnostic_key_down[static_cast<std::size_t>(vk)]) {
        g.diagnostic_key_down[static_cast<std::size_t>(vk)] = true;
        char line[160] = {0};
        std::snprintf(line, sizeof(line),
                      "key vk=0x%02X mods=0x%02X live=0x%02X sample=0x%02X elev=%d",
                      static_cast<unsigned>(vk), static_cast<unsigned>(mods),
                      static_cast<unsigned>(g.live_mods.load(std::memory_order_relaxed)),
                      static_cast<unsigned>(sample_mods_impl()), foreground_is_elevated() ? 1 : 0);
        g_diagnostic_log.try_append(L"screenshot.log", debug_log::make_record(line));
      }
    }
    for (int i = 0; i < hm::kActionCount; ++i) {
      // 已由 RegisterHotKey 接管的动作**不能在这里处理**：必须先让按键进系统输入队列，
      // WM_HOTKEY 才会来；在这里吞掉等于把它变成「既不触发、也不给对方」的死键。
      if ((g_registered_mask.load(std::memory_order_relaxed) & (1u << i)) != 0) continue;
      const hm::Binding b = hm::unpack(g.packed[i].load(std::memory_order_relaxed));
      if (!hm::matches_key(b, mods, vk)) continue;
      // 长按自动重复抑制（3.23.3）。**这是「取消截图后又莫名开始截一张」的根因**：
      // 按住组合键不放时系统会以 ~30Hz 重复投递同一个 KEYDOWN，每次都 PostMessage 一次
      // 动作。覆盖层开着期间那些消息被 active() 挡掉，但覆盖层一关（Esc / 关闭），
      // 队列里剩下的一两条就立刻又开一次截图 —— 表现为「过一会儿自己截了一张」。
      // 判据：同一个 (mods, vk) 还在按下状态（swallowed_key 未清）且距上次投递不足 1 秒
      // → 只吞掉，不再投递。
      const uint32_t token =
          (static_cast<uint32_t>(mods) << 16) | static_cast<uint32_t>(vk);
      const uint32_t prev = g.swallowed_key.load(std::memory_order_relaxed);
      const int64_t now = static_cast<int64_t>(::GetTickCount64());
      if (prev == token && now - g.last_post_ms.load(std::memory_order_relaxed) < 1000) {
        return 1;  // 自动重复：吞掉但不重复触发
      }
      post_action(i);
      g.last_post_ms.store(now, std::memory_order_relaxed);
      g.swallowed_key.store(token, std::memory_order_relaxed);
      return 1;
    }
  }
  return CallNextHookEx(nullptr, code, wparam, lparam);
}

// ── 钩子线程 ──

// 按当前生效值差量装 / 卸钩。**只在钩子线程上调用**，因此两个 HHOOK 变量无需加锁。
void sync_hooks() {
  const DesiredHooks want = read_desired();

  if (want.mouse && g.mouse_hook == nullptr) {
    SetLastError(0);
    g.mouse_hook = SetWindowsHookExW(WH_MOUSE_LL, mouse_hook_proc, GetModuleHandleW(nullptr), 0);
    if (g.mouse_hook == nullptr) {
      set_last_error(GetLastError());
    } else {
      std::lock_guard<std::mutex> lock(g.error_mutex);
      g.last_error.clear();
      g.last_error_code = 0;
    }
  } else if (!want.mouse && g.mouse_hook != nullptr) {
    UnhookWindowsHookEx(g.mouse_hook);
    g.mouse_hook = nullptr;
  }

  if (want.keyboard && g.keyboard_hook == nullptr) {
    g.diagnostic_key_down.fill(false);
    g_diagnostic_log.start();
    // 装钩（或每次重装）都把自记账清零：装钩这一刻之前的按键我们没看见，
    // 留着上一次会话的残留位就会变成「Alt 永远按着」（3.23.3 修的就是这个）。
    g.live_mods.store(0, std::memory_order_relaxed);
    g.live_mods_ms.store(0, std::memory_order_relaxed);
    SetLastError(0);
    g.keyboard_hook =
        SetWindowsHookExW(WH_KEYBOARD_LL, keyboard_hook_proc, GetModuleHandleW(nullptr), 0);
    if (g.keyboard_hook == nullptr) {
      set_last_error(GetLastError());
      g_diagnostic_log.stop();
    } else {
      std::lock_guard<std::mutex> lock(g.error_mutex);
      g.last_error.clear();
      g.last_error_code = 0;
    }
  } else if (!want.keyboard && g.keyboard_hook != nullptr) {
    UnhookWindowsHookEx(g.keyboard_hook);
    g.keyboard_hook = nullptr;
    g_diagnostic_log.stop();
  }

  g.published_mouse_installed.store(g.mouse_hook != nullptr, std::memory_order_relaxed);
  g.published_keyboard_installed.store(g.keyboard_hook != nullptr, std::memory_order_relaxed);

  // 注意：系统级热键**不在这里注册**。RegisterHotKey 要求窗口属于调用线程，
  // 而本函数跑在钩子线程上 —— 见 register_keys() 的说明。

  post_status_if_pending();
}

void uninstall_all() {
  // 系统级热键不在这里撤销：UnregisterHotKey 要与 RegisterHotKey 同一线程（见 stop()）。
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
  g_diagnostic_log.stop();
}

void hook_thread_main(HANDLE ready, std::stop_token stop_token) {
  g.thread_id.store(::GetCurrentThreadId(), std::memory_order_relaxed);
  // stop_token -> 钩子线程消息循环的退出消息。request_stop() 同步触发这里；
  // 若请求早在回调注册前就已发出，stop_callback 构造时也会立刻执行同一条投递。
  std::stop_callback quit_on_stop(stop_token, [] {
    const DWORD tid = g.thread_id.load(std::memory_order_relaxed);
    if (tid != 0) PostThreadMessageW(tid, kMsgHookQuit, 0, 0);
  });
  // 先按当前生效值同步一次：start() 可能晚于 apply_config（配置是在settings_host::load
  // 里读的，那时窗口还没建），所以线程起来后的第一件事就是把钩子补上。
  sync_hooks();
  // 通知 start() 可以返回了（句柄已发布、首次同步已完成）。
  // 不等这一步的话，stop() 可能在 thread_id 还是 0 时 PostThreadMessage 失败 → join 永久阻塞。
  if (ready != nullptr) SetEvent(ready);

  MSG msg;
  while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
    if (msg.message == kMsgHookSync) {
      sync_hooks();
      continue;
    }
    if (msg.message == kMsgHookQuit) break;
    // 低级钩子的回调就是这样被触发的：GetMessage 取走那条内部消息时系统先调我们的
    // 回调。把它原样 DispatchMessage 出去是安全的（hwnd 为空，无窗口会收到），
    // 保留是为了线程同时能承载将来可能的消息。
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
  // 先卸钩再退出线程：UnhookWindowsHookEx 必须在**装它的线程**上调用才语义干净，
  // 而回调里我们读的正是那几个原子量 —— 顺序反了会有一瞬间「已卸但回调还在跑」。
  uninstall_all();
  g.thread_id.store(0, std::memory_order_relaxed);
  g.thread_running.store(false, std::memory_order_relaxed);
}

// 请求钩子线程重新按生效值同步。线程没起来时静默返回（它起来时会自己同步一次）。
void request_sync() {
  const DWORD tid = g.thread_id.load(std::memory_order_relaxed);
  if (tid == 0) return;
  PostThreadMessageW(tid, kMsgHookSync, 0, 0);
}

}  // namespace

void start(HWND hwnd, UINT msg_hotkey, UINT msg_status) {
  g.hwnd.store(hwnd, std::memory_order_relaxed);
  g.msg_hotkey.store(msg_hotkey, std::memory_order_relaxed);
  g.msg_status.store(msg_status, std::memory_order_relaxed);
  // 窗口句柄到位就可以注册系统级热键了（本函数在 UI 线程上，满足 RegisterHotKey 的线程要求）。
  // 放在这里而不是等钩子线程同步：配置可能在窗口创建**之前**就 apply 过了，
  // 那次没有窗口、注册不了，必须在这里补一次。
  register_keys();
  if (g.thread_running.load(std::memory_order_relaxed)) return;  // 幂等：只更新句柄
  g.thread_running.store(true, std::memory_order_relaxed);

  // 起线程并等它把 thread_id 发布出去。用事件而不是 Sleep轮询（tray::start 用的是轮询）：
  // stop() 依赖 thread_id 一定能拿到，否则 PostThreadMessage 会失败并把 join 拖成永久阻塞。
  HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  g.thread = std::jthread([ready](std::stop_token stop_token) {
    hook_thread_main(ready, stop_token);
  });
  if (ready != nullptr) {
    // 正常路径是「立刻置位」；等不到就继续（最坏情况 stop() 走的是 g_thread.joinable()
    // 分支，钩子仍会在进程退出时被卸掉）。
    WaitForSingleObject(ready, 2000);
    CloseHandle(ready);
  }
}

void stop() {
  // 系统级热键：与注册同一线程（UI 线程）撤销，且必须在窗口销毁之后、钩子线程 join 之前做完。
  unregister_keys();
  if (g.thread.joinable()) {
    g.thread.request_stop();  // stop_callback 向线程消息队列投递 kMsgHookQuit
    const DWORD tid = g.thread_id.load(std::memory_order_relaxed);
    if (tid != 0) PostThreadMessageW(tid, kMsgHookQuit, 0, 0);
    g.thread.join();
  }
  // 线程没起来（或已退出）时钩子也可能还挂着（例如首帧 sync 装成功后线程异常退出）：
  // 这里补一次卸，确保不活过调用方（window.cpp 清理序列在 COM / GDI+ 反初始化之前）。
  uninstall_all();
  g.thread_running.store(false, std::memory_order_relaxed);
}

bool running() { return g.thread_running.load(std::memory_order_relaxed); }

void apply_config(bool enabled, int step_percent,
                  const hm::Binding (&bindings)[hm::kActionCount]) {
  g.enabled.store(enabled, std::memory_order_relaxed);
  g.step_percent.store(hm::normalize_step_percent(step_percent), std::memory_order_relaxed);
  for (int i = 0; i < hm::kActionCount; ++i) {
    hm::Binding b = bindings[i];
    hm::normalize(b);  // 先规范化再打包，否则残留的 key_vk 会让两条等价绑定的打包值不同
    g.packed[i].store(hm::pack(b), std::memory_order_relaxed);
  }
  // 组合键变了就立即重注册（本函数在 UI 线程上，满足 RegisterHotKey 的线程要求）。
  // 钩子线程那边的差量装钩照旧走 request_sync。
  register_keys();
  request_sync();
}

bool enabled() { return g.enabled.load(std::memory_order_relaxed); }
int step_percent() { return g.step_percent.load(std::memory_order_relaxed); }

hm::Binding binding_at(hm::Action action) {
  const int i = static_cast<int>(action);
  if (i < 0 || i >= hm::kActionCount) return hm::Binding{};
  return hm::unpack(g.packed[i].load(std::memory_order_relaxed));
}

void copy_bindings(hm::Binding (&out)[hm::kActionCount]) {
  for (int i = 0; i < hm::kActionCount; ++i) {
    out[i] = hm::unpack(g.packed[i].load(std::memory_order_relaxed));
  }
}

bool mouse_hook_installed() { return g.published_mouse_installed.load(std::memory_order_relaxed); }
bool keyboard_hook_installed() {
  return g.published_keyboard_installed.load(std::memory_order_relaxed);
}

std::string last_error() {
  std::lock_guard<std::mutex> lock(g.error_mutex);
  return g.last_error;
}

void set_capture_active(bool active) {
  g.capture.store(active, std::memory_order_relaxed);
  // 进录制时清掉「已吞掉某个键」的残留：录制前若有键被吞掉而抬起没被识别，
  // 这条残留会让录制期间的第一次 KeyUp 被误吞。
  if (active) g.swallowed_key.store(0, std::memory_order_relaxed);
}

bool capture_active() { return g.capture.load(std::memory_order_relaxed); }

// 对外暴露的采样（设置页录制用）。这里也走 current_mods：录制时前台是本进程窗口，
// 采样通常可用；一旦不可用（用户刚点完提权窗口里的东西再回来），自记账能兜住。
uint8_t sample_mods() { return current_mods(); }

int action_from_hotkey_id(unsigned long long id) {
  const long long action = static_cast<long long>(id) - kHotkeyIdBase;
  if (action < 0 || action >= hm::kActionCount) return -1;
  return static_cast<int>(action);
}

std::string register_error() { return g_register_error; }

}  // namespace gui::hotkey_host
