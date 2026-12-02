// 「临时禁用鼠标 / 键盘」的判定纯逻辑（不 include <windows.h>，可由 test_input_lock_math
// 独立链接回归）。
//
// 为什么单独成头：本功能是**把用户自己的输入通道掐掉**的操作，错一个方向都是「本机失控」，
// 而这类错误在开发机上几乎不可能靠手点发现 ——
//   1) 剩余时间取整写反 / 提前释放 → 用户以为锁着，实际没锁（远程控制期间被现场干扰）；
//   2) 到期判据用本地时间而非单调钟 → 系统校时往回跳一小时，键鼠被锁一小时；
//   3) 紧急解锁组合的修饰键判定写成「任一命中」→ Ctrl+U 就把锁解了，等于没有锁；
//   4) 分钟解析静默钳制 → 用户填 240 以为锁 4 小时，实际 120 分钟后解锁，或反过来。
// 与 idle_watch_math.h / monitor_off_countdown.h 同一约定：只依赖标准库，判定与文案都在这里；
// GUI 侧（gui/input_lock.cpp）只做「装钩子、挡事件、计时、投递消息」。
//
// ⚠ 能力边界（界面必须如实写出来，不要当成 bug 去修）：
//   · 拦截走 WH_MOUSE_LL / WH_KEYBOARD_LL 低级钩子，且**放行 LL*_INJECTED 标记的注入输入**
//     —— 这正是「远程控制仍可操作」的前提；反过来，触摸 / 触控笔经系统 promote 成注入鼠标
//     消息，也会一并穿过。
//   · 客户端清单是 asInvoker（非提权），拦不住发往更高完整性级别窗口（UAC 确认框、任务管理器）
//     的输入；`Ctrl+Alt+Del` 永远由系统处理，任何钩子都拦不住。
#pragma once

#include <cstdint>
#include <string>

namespace gui {
namespace input_lock_math {

// ───────────────────────── 时长（分钟）─────────────────────────

inline constexpr int kDefaultMinutes = 15;
inline constexpr int kMinMinutes = 1;
// 上限 120（2 小时）：本功能是「远程控制期间的临时措施」，不是让用户把机器永久锁死的开关。
inline constexpr int kMaxMinutes = 120;
inline constexpr int64_t kMinuteMs = 60000;

// 只接受纯整数（容忍首尾空白）且落在 [kMinMinutes, kMaxMinutes]；其余一律 false，
// 调用方应 Toast 提示（0 / 负数 / 小数 / 非数字都不入库）。
inline bool parse_minutes(const std::string& text, int& minutes) {
  const size_t begin = text.find_first_not_of(" \t\r\n");
  if (begin == std::string::npos) return false;
  const size_t end = text.find_last_not_of(" \t\r\n");
  int value = 0;
  for (size_t i = begin; i <= end; ++i) {
    const char c = text[i];
    if (c < '0' || c > '9') return false;
    value = value * 10 + (c - '0');
    if (value > kMaxMinutes) return false;  // 越界即拒绝，顺带防溢出
  }
  if (value < kMinMinutes || value > kMaxMinutes) return false;
  minutes = value;
  return true;
}

// 读取可能被手改过的配置：<=0 退默认（**不是**退 0 —— 这里没有「关闭」档，
// 关闭由「两个开关都关」表达），>上限钳到上限。
inline int normalize_minutes(int minutes) {
  if (minutes < kMinMinutes) return kDefaultMinutes;
  if (minutes > kMaxMinutes) return kMaxMinutes;
  return minutes;
}

inline int64_t minutes_to_ms(int minutes) {
  return static_cast<int64_t>(normalize_minutes(minutes)) * kMinuteMs;
}

// ───────────────────────── 3 秒反悔窗口 ─────────────────────────
//
// 本机点击开关时先倒计时 3 秒再真正生效：鼠标一锁就再也点不到「取消」，
// 误点的代价是「只能靠紧急组合或等 15 分钟」，必须留一个反悔窗口。
// 远程指令**不走**这个窗口（无人值守时反悔窗口只会白白晚 3 秒，且没人能取消）。
inline constexpr int64_t kArmCountdownMs = 3000;
// 「已取消禁用」提示的展示时长（与息屏的 kMonitorOffHintMs 同款）。
inline constexpr int64_t kCancelledHintMs = 2500;

// 倒计时剩余秒数（向上取整：剩 2999ms 时要显示 3 秒而不是 2 秒，
// 否则刚点下去的第一帧会显示 "2 秒后…"，用户以为已经开始倒数很久了）。
inline int countdown_seconds(int64_t remain_ms) {
  if (remain_ms <= 0) return 0;
  return static_cast<int>((remain_ms + 999) / 1000);
}

// ───────────────────────── 紧急解锁组合 ─────────────────────────
//
// Ctrl + Alt + Shift + U。三条约束：
//   · 必须四个键同时按下（mods 用「全含」判定，漏判一个都算没按 —— 见 matches_emergency）；
//   · 不写成可配置项：可配置就等于「用户改完忘了」，而在被锁住的状态下没有第二次机会；
//   · 界面必须明写（设置页风险提示常驻），否则被控端现场人员无从自救。
inline constexpr int kVkEmergency = 0x55;  // 'U'（VK_U 的值，这里不引 windows.h）
inline constexpr uint32_t kModCtrl = 1u << 0;
inline constexpr uint32_t kModAlt = 1u << 1;
inline constexpr uint32_t kModShift = 1u << 2;
inline constexpr uint32_t kEmergencyMods = kModCtrl | kModAlt | kModShift;
inline constexpr const char* kEmergencyHotkeyText = "Ctrl+Alt+Shift+U";

// 是否命中紧急解锁组合。mods 必须**包含**三个修饰键（多按了 Win 也算命中 ——
// 用户在慌乱里多按一个键不该让自救失效），vk 必须正好是 U。
inline bool matches_emergency(int vk, uint32_t mods) {
  if (vk != kVkEmergency) return false;
  return (mods & kEmergencyMods) == kEmergencyMods;
}

// 修饰键族位：把**物理键的左右码**与通用码归到同一族。
//
// 为什么必须认左右码（3.21.1 修的缺陷）：低级键盘钩子拿到的 `vkCode` 是**物理键**的码，
// 左 Ctrl 是 VK_LCONTROL(0xA2) 而不是 VK_CONTROL(0x11)。原先的判定靠
// `GetAsyncKeyState(VK_CONTROL)` 现采，但本钩子把每一个按键（含修饰键）都吞掉了 ——
// 实测吞键之后异步键状态与手指不同步，三键按住时采样仍可能为 0，于是组合**永不命中**，
// 被锁住的人只能等倒计时到期。改为在回调里对左右码自行记账（钩子能看到每一个按键事件），
// 这条路才与手指严格同步；这也顺便让「先按 U 再补修饰键」这种顺序能命中。
inline uint32_t modifier_bit_for_vk(int vk) {
  switch (vk) {
    case 0x11:  // VK_CONTROL
    case 0xA2:  // VK_LCONTROL
    case 0xA3:  // VK_RCONTROL
      return kModCtrl;
    case 0x12:  // VK_MENU
    case 0xA4:  // VK_LMENU
    case 0xA5:  // VK_RMENU
      return kModAlt;
    case 0x10:  // VK_SHIFT
    case 0xA0:  // VK_LSHIFT
    case 0xA1:  // VK_RSHIFT
      return kModShift;
    default:
      return 0;
  }
}

// 一次按键事件 → 新的修饰键状态（按下置位、松开清位；非修饰键原样返回）。
// 左右两枚同类修饰键会共用一位：松开左 Ctrl 而右 Ctrl 仍按着时该位会被清掉 ——
// 这个方向是**安全**的（只会让解锁更早失效于「必须再按一次」），不会造成误解锁。
inline uint32_t apply_modifier_event(uint32_t mods, int vk, bool down) {
  const uint32_t bit = modifier_bit_for_vk(vk);
  if (bit == 0) return mods;
  return down ? (mods | bit) : (mods & ~bit);
}

// 本次按键事件是否构成紧急解锁。**调用方必须先把该事件并进 mods / u_down 再调用**
// （也就是用「事件处理完之后」的状态判定，否则 U 自己那一下永远差一位）。
//
// 两种命中形态都要认：
//   · U 按下时三个修饰键已全按（常规顺序：先按修饰键再按 U）；
//   · 最后一枚修饰键按下时 U 已经按着（先按 U 再补修饰键 —— 手忙时很常见）。
// 只认**按下**事件：松开任何一个键都不该触发，否则「松手解锁」会让人莫名其妙。
inline bool emergency_unlock_event(int vk, bool down, uint32_t mods, bool u_down) {
  if (!down) return false;
  if ((mods & kEmergencyMods) != kEmergencyMods) return false;
  if (vk == kVkEmergency) return true;
  return u_down && modifier_bit_for_vk(vk) != 0;
}

// ───────────────────────── 设备集合与文案 ─────────────────────────

inline bool any_locked(bool mouse, bool keyboard) { return mouse || keyboard; }

// 「鼠标与键盘」/「鼠标」/「键盘」/「」（都没锁）。状态行与 Toast 共用一份，
// 免得两处各写一套导致「界面说键盘、Toast 说鼠标」。
inline std::string devices_label(bool mouse, bool keyboard) {
  if (mouse && keyboard) return "鼠标与键盘";
  if (mouse) return "鼠标";
  if (keyboard) return "键盘";
  return std::string();
}

// ───────────────────────── 剩余时间 ─────────────────────────

// 剩余毫秒 → 文案。超过 1 分钟用「N 分 N 秒」，不足 1 分钟只写秒
// （「0 分 45 秒」读起来像还剩不到 1 秒）。
inline std::string format_remaining(int64_t remain_ms) {
  if (remain_ms < 0) remain_ms = 0;
  const int64_t total_sec = (remain_ms + 999) / 1000;  // 向上取整：剩 1ms 也要显示 1 秒
  const int64_t minutes = total_sec / 60;
  const int64_t seconds = total_sec % 60;
  if (minutes <= 0) return std::to_string(seconds) + " 秒";
  return std::to_string(minutes) + " 分 " + std::to_string(seconds) + " 秒";
}

// ───────────────────────── 状态行 ─────────────────────────

struct StatusInputs {
  // ── 生效值（input_lock 的原子量回读，不是 UiState 的镜像）──
  bool mouse = false;
  bool keyboard = false;
  int64_t remain_ms = 0;
  // ── 钩子线程 ──
  bool host_running = true;
  bool mouse_installed = true;
  bool keyboard_installed = true;
  std::string error;  // 装钩失败原因（成功时为空）
  // ── 界面瞬时态 ──
  bool pending = false;          // 3 秒反悔窗口在途
  int pending_seconds = 0;       // 倒计时剩余秒数（向上取整）
  bool pending_mouse = false;    // 到点后要落成的目标
  bool pending_keyboard = false;
  bool cancelled_hint = false;   // 「已取消禁用」提示窗口
};

// 优先级（从上到下，先命中先返回）：不可用 → 反悔窗口 → 取消提示 → 装钩失败 → 已禁用 → 未开启。
// 装钩失败必须排在「已禁用」之前：否则界面会显示「已禁用 · 剩余 14 分」而实际一个钩子都没挂上，
// 用户以为锁住了、现场动一下鼠标就发现根本没锁 —— 这是本工程最忌讳的「静默失灵」。
inline std::string status_text(const StatusInputs& in) {
  if (!in.host_running) return "输入拦截不可用（当前运行方式没有钩子线程）";
  if (in.pending) {
    const std::string target = devices_label(in.pending_mouse, in.pending_keyboard);
    return std::to_string(in.pending_seconds) + " 秒后禁用" +
           (target.empty() ? std::string("键鼠") : target) + "，点「取消」可撤回";
  }
  if (in.cancelled_hint) return "已取消禁用";

  const bool mouse_broken = in.mouse && !in.mouse_installed;
  const bool keyboard_broken = in.keyboard && !in.keyboard_installed;
  if (mouse_broken || keyboard_broken) {
    const std::string who = devices_label(mouse_broken, keyboard_broken);
    return (who.empty() ? std::string("钩子") : who + "钩子") + "未挂载：" +
           (in.error.empty() ? std::string("未知原因") : in.error);
  }

  if (any_locked(in.mouse, in.keyboard)) {
    return devices_label(in.mouse, in.keyboard) + "已禁用 · 剩余 " +
           format_remaining(in.remain_ms) + " · 紧急解除 " + kEmergencyHotkeyText;
  }
  return "未开启 · 关闭时不安装任何钩子，CPU 开销为 0";
}

// 能力边界说明（常驻一行，不随开关跳版）。它必须在用户**点之前**就能看到，
// 因此与 hotkey 的「代价说明」同款：常驻占位、恒存在。
inline constexpr const char* kBoundaryNote =
    "紧急解除 Ctrl+Alt+Shift+U；休眠 / 睡眠 / 锁屏 / 注销 / 关机自动解除；"
    "非管理员运行时送往高权限窗口（UAC、任务管理器）的输入不受拦";

}  // namespace input_lock_math
}  // namespace gui
