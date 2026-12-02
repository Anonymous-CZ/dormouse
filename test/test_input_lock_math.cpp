// 单元测试：「临时禁用鼠标 / 键盘」的判定纯逻辑（gui/input_lock_math.h）。
// 覆盖点：分钟解析与归一（非法值必须拒绝而不是静默钳制）、剩余时间向上取整与文案、
//         紧急解锁组合的修饰键全含判定、设备集合文案、状态行的优先级
//         （不可用 → 反悔窗口 → 取消提示 → 装钩失败 → 已禁用 → 未开启）。
// 这些方向的错误都表现为「本机失控」或「以为锁住了其实没锁」，在开发机上靠手点发现不了。
#include <cstdio>
#include <string>

#include "gui/input_lock_math.h"

namespace {

int g_fail = 0;

#define CHECK(cond, name)                                                     \
  do {                                                                        \
    if (cond) {                                                               \
      std::printf("[PASS] %s\n", name);                                       \
    } else {                                                                  \
      std::printf("[FAIL] %s\n", name);                                       \
      ++g_fail;                                                               \
    }                                                                         \
  } while (0)

using namespace gui::input_lock_math;

void test_parse_minutes() {
  int v = 0;
  CHECK(parse_minutes("15", v) && v == 15, "正常分钟");
  CHECK(parse_minutes(" 1 ", v) && v == 1, "容忍首尾空白与下限");
  CHECK(parse_minutes("120", v) && v == 120, "上限可接受");
  CHECK(!parse_minutes("0", v), "0 拒绝（本功能没有 0 分钟档）");
  CHECK(!parse_minutes("121", v), "超上限拒绝");
  CHECK(!parse_minutes("-5", v), "负数拒绝");
  CHECK(!parse_minutes("1.5", v), "小数拒绝");
  CHECK(!parse_minutes("abc", v), "非数字拒绝");
  CHECK(!parse_minutes("  ", v), "纯空白拒绝");
  CHECK(!parse_minutes("", v), "空串拒绝");
}

void test_normalize_minutes() {
  CHECK(normalize_minutes(0) == kDefaultMinutes, "0 退默认（不是退 0）");
  CHECK(normalize_minutes(-7) == kDefaultMinutes, "负数退默认");
  CHECK(normalize_minutes(999) == kMaxMinutes, "超上限钳到上限");
  CHECK(normalize_minutes(1) == 1, "下限不动");
  CHECK(normalize_minutes(120) == 120, "上限不动");
  CHECK(normalize_minutes(30) == 30, "正常值不动");
  CHECK(minutes_to_ms(15) == 15 * kMinuteMs, "分钟换算毫秒");
  CHECK(minutes_to_ms(0) == static_cast<int64_t>(kDefaultMinutes) * kMinuteMs,
        "非法值按默认值换算");
}

void test_remaining() {
  // 向上取整：剩 1ms 也要显示 1 秒，否则最后一秒会直接消失
  CHECK(countdown_seconds(1) == 1, "1ms 向上取整为 1 秒");
  CHECK(countdown_seconds(2999) == 3, "2999ms 显示 3 秒（刚点下去不能显示 2）");
  CHECK(countdown_seconds(3000) == 3, "整 3 秒");
  CHECK(countdown_seconds(0) == 0, "0 就是 0");
  CHECK(countdown_seconds(-100) == 0, "负数按 0 处理");

  CHECK(format_remaining(0) == "0 秒", "零剩余");
  CHECK(format_remaining(999) == "1 秒", "不足 1 秒向上取整");
  CHECK(format_remaining(45000) == "45 秒", "不足 1 分钟只写秒");
  CHECK(format_remaining(60000) == "1 分 0 秒", "整分钟");
  CHECK(format_remaining(750000) == "12 分 30 秒", "12 分 30 秒");
  CHECK(format_remaining(-1) == "0 秒", "负数钳到 0");
}

void test_emergency() {
  // 三个修饰键**全含**才算命中：少一个都不行（写成「任一命中」等于没锁）
  CHECK(matches_emergency(kVkEmergency, kModCtrl | kModAlt | kModShift), "四键齐按命中");
  CHECK(!matches_emergency(kVkEmergency, kModCtrl | kModAlt), "缺 Shift 不命中");
  CHECK(!matches_emergency(kVkEmergency, kModCtrl | kModShift), "缺 Alt 不命中");
  CHECK(!matches_emergency(kVkEmergency, kModAlt | kModShift), "缺 Ctrl 不命中");
  CHECK(!matches_emergency('K', kModCtrl | kModAlt | kModShift), "修饰键齐但主键不对");
  CHECK(!matches_emergency(kVkEmergency, 0), "没按修饰键");
  // 多按了 Win 之类不该让自救失效（慌乱里多按一个键是常态）
  CHECK(matches_emergency(kVkEmergency, kModCtrl | kModAlt | kModShift | (1u << 3)),
        "额外修饰键不影响");
  CHECK(std::string(kEmergencyHotkeyText) == "Ctrl+Alt+Shift+U", "展示文案与常量同源");
}

// 3.21.1 回归：紧急解锁必须靠「回调自行记账」，而不是回调里现采异步键状态。
// 缺陷现场是「键盘已禁用时三键按住 + U 完全没反应」（吞键让 GetAsyncKeyState 失真），
// 而这类失败在界面上只表现为「按了没反应」，只能靠下面这些断言钉住：
//   · 物理码是左右分开的（VK_LCONTROL = 0xA2，不是 VK_CONTROL = 0x11）；
//   · 记账必须能置位 / 清位；
//   · 「先按 U 再补修饰键」也要能命中（手忙时的常见顺序）；
//   · 松开任何键都不能触发（否则会变成「松手解锁」）。
void test_emergency_state_machine() {
  CHECK(modifier_bit_for_vk(0xA2) == kModCtrl, "左 Ctrl 归 Ctrl 族");
  CHECK(modifier_bit_for_vk(0xA3) == kModCtrl, "右 Ctrl 归 Ctrl 族");
  CHECK(modifier_bit_for_vk(0x11) == kModCtrl, "通用 VK_CONTROL 也认");
  CHECK(modifier_bit_for_vk(0xA4) == kModAlt, "左 Alt 归 Alt 族");
  CHECK(modifier_bit_for_vk(0xA5) == kModAlt, "右 Alt 归 Alt 族");
  CHECK(modifier_bit_for_vk(0xA0) == kModShift, "左 Shift 归 Shift 族");
  CHECK(modifier_bit_for_vk(0xA1) == kModShift, "右 Shift 归 Shift 族");
  CHECK(modifier_bit_for_vk(kVkEmergency) == 0, "U 不是修饰键");

  // 记账：按下置位、松开清位
  uint32_t mods = 0;
  mods = apply_modifier_event(mods, 0xA2, true);
  mods = apply_modifier_event(mods, 0xA4, true);
  mods = apply_modifier_event(mods, 0xA0, true);
  CHECK(mods == kEmergencyMods, "三个物理修饰键按住 = 状态全齐");
  mods = apply_modifier_event(mods, 0xA0, false);
  CHECK((mods & kModShift) == 0, "松开左 Shift 清掉该位");
  CHECK(!emergency_unlock_event(kVkEmergency, true, mods, true), "缺 Shift 不命中");

  // 常规顺序：先修饰键、后 U
  CHECK(emergency_unlock_event(kVkEmergency, true, kEmergencyMods, true), "三键 + U 命中");
  CHECK(!emergency_unlock_event(kVkEmergency, false, kEmergencyMods, false),
        "U 的松开事件不触发");

  // 先按 U 再补最后一枚修饰键
  const uint32_t partial = kModCtrl | kModAlt;
  CHECK(emergency_unlock_event(0xA0, true, partial | kModShift, true),
        "先按 U 再补 Shift 也命中");
  CHECK(!emergency_unlock_event(0xA0, true, partial | kModShift, false),
        "U 没按着时补修饰键不命中");

  CHECK(!emergency_unlock_event('K', true, kEmergencyMods, true), "凑齐后按别的键不命中");
  CHECK(!emergency_unlock_event(0xA2, false, kEmergencyMods, true), "松开修饰键不触发");

  // 新旧口径在标准组合上必须一致（matches_emergency 仍被别处引用）
  CHECK(matches_emergency(kVkEmergency, kEmergencyMods) ==
            emergency_unlock_event(kVkEmergency, true, kEmergencyMods, true),
        "新旧口径在标准组合上一致");
}

void test_devices_label() {
  CHECK(devices_label(false, false).empty(), "都没锁时为空");
  CHECK(devices_label(true, false) == "鼠标", "只锁鼠标");
  CHECK(devices_label(false, true) == "键盘", "只锁键盘");
  CHECK(devices_label(true, true) == "鼠标与键盘", "两个都锁");
  CHECK(any_locked(false, false) == false, "any_locked 假");
  CHECK(any_locked(false, true) == true, "any_locked 真");
}

void test_status_priority() {
  StatusInputs in;
  // 1) 线程没起来：必须是「不可用」，不能显示「未开启」蒙混过去
  in.host_running = false;
  CHECK(status_text(in).find("不可用") != std::string::npos, "钩子线程未起 → 不可用");

  // 2) 反悔窗口优先于一切（含「已禁用」）
  in = StatusInputs{};
  in.pending = true;
  in.pending_seconds = 3;
  in.pending_mouse = true;
  in.pending_keyboard = true;
  CHECK(status_text(in).find("3 秒后禁用鼠标与键盘") != std::string::npos, "反悔窗口文案");
  CHECK(status_text(in).find("撤回") != std::string::npos, "提示可撤回");

  // 只勾鼠标时不能写成「鼠标与键盘」
  in.pending_keyboard = false;
  CHECK(status_text(in).find("3 秒后禁用鼠标，") != std::string::npos, "只锁鼠标的倒计时文案");

  // 3) 取消提示
  in = StatusInputs{};
  in.cancelled_hint = true;
  CHECK(status_text(in) == "已取消禁用", "取消提示");

  // 4) 装钩失败优先于「已禁用」：不能显示「已禁用 · 剩余 14 分」而其实一个钩子都没挂
  in = StatusInputs{};
  in.mouse = true;
  in.mouse_installed = false;
  in.remain_ms = 14 * kMinuteMs;
  in.error = "系统拒绝安装低级输入钩子（可能有安全软件拦截）";
  const std::string broken = status_text(in);
  CHECK(broken.find("未挂载") != std::string::npos, "装钩失败必须暴露");
  CHECK(broken.find("已禁用") == std::string::npos, "失败时不得谎称已禁用");

  // 5) 正常锁定：设备名 + 剩余时间 + 紧急组合
  in = StatusInputs{};
  in.keyboard = true;
  in.keyboard_installed = true;
  in.remain_ms = 750000;
  const std::string locked = status_text(in);
  CHECK(locked.find("键盘已禁用") != std::string::npos, "锁定文案带设备名");
  CHECK(locked.find("12 分 30 秒") != std::string::npos, "锁定文案带剩余时间");
  CHECK(locked.find(kEmergencyHotkeyText) != std::string::npos, "锁定文案带紧急解除组合");

  // 6) 未开启
  in = StatusInputs{};
  const std::string off = status_text(in);
  CHECK(off.find("未开启") != std::string::npos, "未开启");
  CHECK(off.find("开销为 0") != std::string::npos, "关闭时零开销要写出来");

  // 边界说明必须提到紧急组合与自动解除时机（用户要在点之前看到）
  const std::string note = kBoundaryNote;
  CHECK(note.find(kEmergencyHotkeyText) != std::string::npos, "边界说明含紧急组合");
  CHECK(note.find("休眠") != std::string::npos, "边界说明含休眠");
  CHECK(note.find("锁屏") != std::string::npos, "边界说明含锁屏");
  CHECK(note.find("UAC") != std::string::npos, "边界说明含提权局限");
}

}  // namespace

int main() {
  test_parse_minutes();
  test_normalize_minutes();
  test_remaining();
  test_emergency();
  test_emergency_state_machine();
  test_devices_label();
  test_status_priority();
  if (g_fail == 0) {
    std::printf("\nALL PASS\n");
    return 0;
  }
  std::printf("\n%d FAILED\n", g_fail);
  return 1;
}
