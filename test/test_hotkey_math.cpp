// 单元测试：全局热键纯逻辑（gui/hotkey_math.h）。
// 该头刻意不 include <windows.h>，因此本测试的**被测代码**不依赖 Win32；本文件自己包含
// <windows.h> 只为在末尾用 static_assert 把hotkey_math 自带的 VK 常量与 Win32 真值对拍。
//
// 覆盖点：打包/解包往返、规范化、和弦解析的容错与顺序无关、格式化与解析互逆、步进档位
// 归一、命中判定、冲突检测、默认值。
//
// 写法约定：所有条件里带聚合初始化（形如 Binding{a, b, c}）的断言都要给条件**再加一层
// 括号** —— 预处理器不把花括号当成分组符，否则逗号会被当成第二个宏参数。
#include <cstdio>
#include <string>

#include <windows.h>  // 仅用于与 hotkey_math 自带常量对拍（见文件末尾的 static_assert）

#include "gui/hotkey_math.h"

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

#define CHECK_STR(actual, expected, name)                                     \
  do {                                                                        \
    const std::string a_ = (actual);                                          \
    const std::string e_ = (expected);                                        \
    if (a_ == e_) {                                                           \
      std::printf("[PASS] %s\n", name);                                       \
    } else {                                                                  \
      std::printf("[FAIL] %s (actual=\"%s\" expected=\"%s\")\n", name,        \
                  a_.c_str(), e_.c_str());                                    \
      ++g_fail;                                                               \
    }                                                                         \
  } while (0)

using hotkey_math::Action;
using hotkey_math::Binding;
using hotkey_math::Trigger;
namespace hm = hotkey_math;

// ───────────────────────── 规范化与打包 ─────────────────────────

void test_normalize() {
  Binding c;
  c.mods = 0xFF;  // 手改配置塞进来的高位
  c.trigger = Trigger::WheelUp;
  c.key_vk = 'K';  // 滚轮类绑定不该带主键
  hm::normalize(c);
  CHECK(c.mods == hm::kModMask, "normalize 掩掉 mods 高位");
  CHECK(c.key_vk == 0, "normalize 清掉非按键类绑定的主键");

  Binding bad;
  bad.mods = 0;
  bad.trigger = static_cast<Trigger>(99);  // 越界触发器
  bad.key_vk = 'K';
  hm::normalize(bad);
  CHECK(bad.trigger == Trigger::None, "normalize 把越界触发器退成未设置");

  Binding oob_key;
  oob_key.mods = hm::kModAlt;
  oob_key.trigger = Trigger::Key;
  oob_key.key_vk = 9999;  // 不存在的 VK
  hm::normalize(oob_key);
  CHECK(oob_key.trigger == Trigger::None, "越界主键退成未设置（宁可不绑）");

  Binding ok_key;
  ok_key.mods = hm::kModAlt | hm::kModShift;
  ok_key.trigger = Trigger::Key;
  ok_key.key_vk = 'K';
  hm::normalize(ok_key);
  CHECK(ok_key.trigger == Trigger::Key && ok_key.key_vk == 'K',
        "合法按键绑定不被 normalize 改动");

  // 裸键（无修饰键）退成未设置：否则钩子会吞掉该键在全系统的每一次按下。
  Binding bare_key;
  bare_key.mods = 0;
  bare_key.trigger = Trigger::Key;
  bare_key.key_vk = 'K';
  hm::normalize(bare_key);
  CHECK(bare_key.trigger == Trigger::None && bare_key.key_vk == 0,
        "normalize 把裸键退成未设置");
}

void test_pack_unpack() {
  const Binding c{hm::kModCtrl | hm::kModShift, Trigger::Key, 'K'};
  CHECK(hm::unpack(hm::pack(c)) == c, "按键绑定 pack/unpack 往返");

  const Binding w{hm::kModAlt, Trigger::WheelDown, 0};
  CHECK(hm::unpack(hm::pack(w)) == w, "滚轮绑定 pack/unpack 往返");

  const Binding empty;
  CHECK(hm::unpack(hm::pack(empty)) == empty, "未设置绑定 pack/unpack 往返");

  // 打包布局：mods 低 4 位 / trigger 占 4..7 位 / 主键占 8..15 位。
  // 这条布局是「钩子线程一次 atomic 读就能拿到整条绑定」的前提，改了要同步改 hotkey_host。
  CHECK(hm::pack(w) == (hm::kModAlt | (static_cast<uint32_t>(Trigger::WheelDown) << 4)),
        "滚轮绑定的打包位布局");
  CHECK(hm::pack(c) == (hm::kModCtrl | hm::kModShift |
                        (static_cast<uint32_t>(Trigger::Key) << 4) |
                        (static_cast<uint32_t>('K') << 8)),
        "按键绑定的打包位布局");

  // 不同绑定不得打包成同一个值（否则钩子会把两条绑定当成一条）。
  CHECK(hm::pack(w) != hm::pack(c), "不同绑定打包值不同");
  const Binding up{hm::kModAlt, Trigger::WheelUp, 0};
  CHECK(hm::pack(up) != hm::pack(w), "滚轮上/下打包值不同");
}

// ───────────────────────── 解析 ─────────────────────────

void test_parse_chord() {
  Binding c;

  CHECK((hm::parse_chord("alt+wheel_up", c) &&
         c == Binding{hm::kModAlt, Trigger::WheelUp, 0}),
        "解析 alt+wheel_up");
  CHECK((hm::parse_chord("alt+wheel_down", c) &&
         c == Binding{hm::kModAlt, Trigger::WheelDown, 0}),
        "解析 alt+wheel_down");
  CHECK((hm::parse_chord("ctrl+shift+k", c) &&
         c == Binding{hm::kModCtrl | hm::kModShift, Trigger::Key, 'K'}),
        "解析 ctrl+shift+k");
  CHECK((hm::parse_chord("alt+F5", c) && c == Binding{hm::kModAlt, Trigger::Key, 0x74}),
        "解析 alt+F5（大小写不敏感）");
  CHECK((hm::parse_chord("wheel_up+alt", c) &&
         c == Binding{hm::kModAlt, Trigger::WheelUp, 0}),
        "修饰键写在触发器之后同样接受（顺序无关）");

  // 顺序无关 + 分隔符两侧空格容忍
  CHECK((hm::parse_chord("shift+ctrl + wheel_down", c) &&
         c == Binding{hm::kModCtrl | hm::kModShift, Trigger::WheelDown, 0}),
        "修饰键顺序无关 + 空格容忍");
  CHECK((hm::parse_chord("  CTRL + ALT + Wheel_Up  ", c) &&
         c == Binding{hm::kModCtrl | hm::kModAlt, Trigger::WheelUp, 0}),
        "整体首尾空格 + 大写触发器词");

  // 「未设置」的三种写法
  CHECK(hm::parse_chord("", c) && c.trigger == Trigger::None, "空串 = 未设置");
  CHECK(hm::parse_chord("   ", c) && c.trigger == Trigger::None, "全空格 = 未设置");
  CHECK(hm::parse_chord("none", c) && c.trigger == Trigger::None, "none = 未设置");

  // 具名键
  CHECK(hm::parse_chord("ctrl+space", c) && c.key_vk == hm::kVkSpace, "解析具名键 space");
  CHECK(hm::parse_chord("alt+f12", c) && c.key_vk == 0x7B, "解析 f12");
  CHECK(hm::parse_chord("win+up", c) && c.key_vk == hm::kVkUp, "解析方向键 up");
  CHECK(hm::parse_chord("ctrl+pageup", c) && c.key_vk == hm::kVkPageUp, "解析 pageup");

  // 非法输入一律 false（调用方据此退默认，而不是退化成相邻动作）
  CHECK(!hm::parse_chord("alt+", c), "尾随分隔符非法");
  CHECK(!hm::parse_chord("alt++wheel_up", c), "连续分隔符非法");
  CHECK(!hm::parse_chord("+alt", c), "首部分隔符非法");
  CHECK(!hm::parse_chord("alt+nonsense", c), "未知词非法");
  CHECK(!hm::parse_chord("ctrl+ctrl+k", c), "重复修饰键非法");
  CHECK(!hm::parse_chord("alt", c), "只有修饰键没有触发器非法");
  CHECK(!hm::parse_chord("ctrl+key", c), "key 触发器缺主键非法");
  CHECK(!hm::parse_chord("ctrl+alt+none", c), "none 不能与修饰键混写");
  CHECK(!hm::parse_chord("alt+wheel_up+wheel_down", c), "两个触发器非法");
  CHECK(!hm::parse_chord("ctrl+alt", c), "两个修饰键但没有触发器非法");

  // 裸键（无任何修饰键）**解析成功但退成未设置**，而不是解析失败：
  // 它的运行期语义是「吞掉系统里该键的每一次按下」，绝不能因为一次手改配置而成立。
  CHECK(hm::parse_chord("k", c) && c.trigger == Trigger::None,
        "裸主键（无修饰键）退成未设置");
  CHECK(hm::parse_chord("k", c) && c.key_vk == 0, "裸主键退成未设置后主键一并清零");
  CHECK(hm::binding_to_key(Binding{0, Trigger::Key, 'K'}).empty(),
        "裸主键绑定不写出配置串");
}

// ───────────────────────── 格式化与往返 ─────────────────────────

void test_format_roundtrip() {
  // 格式化 → 解析 必须回到同一条绑定。这是「配置写得出去就一定读得回来」的唯一保证。
  const Binding saved[hm::kActionCount] = {
      {hm::kModAlt, Trigger::WheelUp, 0},
      {hm::kModAlt, Trigger::WheelDown, 0},
      {hm::kModCtrl | hm::kModAlt | hm::kModShift | hm::kModWin, Trigger::Key, 0x77},
      {hm::kModCtrl, Trigger::Key, '0'},
  };
  for (int i = 0; i < hm::kActionCount; ++i) {
    Binding back;
    const std::string key = hm::binding_to_key(saved[i]);
    CHECK(hm::parse_chord(key, back), ("往返解析成功: " + key).c_str());
    CHECK(back == saved[i], ("往返逐字段相等: " + key).c_str());
  }

  // 未设置的往返（空串 ↔ 未设置）
  Binding none_binding;
  Binding back;
  CHECK(hm::binding_to_key(none_binding).empty(), "未设置的配置串是空串");
  CHECK(hm::parse_chord(hm::binding_to_key(none_binding), back) &&
            back.trigger == Trigger::None,
        "未设置往返");

  // 规范化输出：修饰键固定按 ctrl→alt→shift→win 排列（便于肉眼比对两行差异）
  CHECK_STR(hm::binding_to_key(Binding{hm::kModWin | hm::kModAlt, Trigger::WheelUp, 0}),
            "alt+win+wheel_up", "配置串里修饰键按固定顺序排列");
  CHECK_STR(hm::binding_to_key(Binding{hm::kModAlt, Trigger::WheelUp, 0}), "alt+wheel_up",
            "配置串格式：alt+wheel_up");
  CHECK_STR(hm::binding_to_key(Binding{0, Trigger::WheelDown, 0}), "wheel_down",
            "无修饰键的配置串");

  // 界面文案（中文）与配置串（ASCII）分开
  CHECK_STR(hm::binding_label(Binding{}), "未设置", "未设置的界面文案");
  CHECK_STR(hm::binding_label(Binding{hm::kModAlt, Trigger::WheelUp, 0}), "Alt + 滚轮上",
            "界面文案：Alt + 滚轮上");
  CHECK_STR(hm::binding_label(Binding{hm::kModCtrl, Trigger::Key, 'K'}), "Ctrl + k",
            "界面文案：Ctrl + k");
  CHECK_STR(hm::binding_label(Binding{0, Trigger::WheelDown, 0}), "滚轮下",
            "无修饰键时界面文案不带 + 号");
  // 不可还原的主键（如 VK_F13 在表外）→ 界面显示 "?"，配置串宁可写空也不写垃圾
  CHECK_STR(hm::binding_label(Binding{hm::kModAlt, Trigger::Key, 0x7C}), "Alt + ?",
            "表外主键显示 ?");
  CHECK_STR(hm::binding_to_key(Binding{hm::kModAlt, Trigger::Key, 0x7C}), "",
            "表外主键不写出配置串");
}

// ───────────────────────── 步进档位 ─────────────────────────

void test_step_percent() {
  CHECK(hm::normalize_step_percent(1) == 1, "步进 1 保持");
  CHECK(hm::normalize_step_percent(2) == 2, "步进 2 保持");
  CHECK(hm::normalize_step_percent(5) == 5, "步进 5 保持");
  CHECK(hm::normalize_step_percent(10) == 10, "步进 10 保持");
  CHECK(hm::normalize_step_percent(0) == 1, "步进 0 → 最近档 1");
  CHECK(hm::normalize_step_percent(-5) == 1, "步进负数 → 最近档 1");
  CHECK(hm::normalize_step_percent(11) == 10, "步进越界 → 最近档 10");
  CHECK(hm::normalize_step_percent(9999) == 10, "步进极大值 → 10");
  // 「最近档」而不是「夹紧」：夹紧会让 3 变成仍是非法档的 3，分段控件就没有任何一格被选中。
  CHECK(hm::normalize_step_percent(3) == 2, "步进 3 → 最近档 2");
  CHECK(hm::normalize_step_percent(4) == 5, "步进 4 → 最近档 5");
  CHECK(hm::normalize_step_percent(6) == 5, "步进 6 → 5（该表下无平手，最近档唯一）");
  CHECK(hm::normalize_step_percent(7) == 5, "步进 7 → 最近档 5");
  CHECK(hm::normalize_step_percent(8) == 10, "步进 8 → 最近档 10");

  // 归一后的值必须恒为合法档（这是 normalize 用「最近档」而非「夹紧」的唯一理由）
  bool all_valid = true;
  for (int v = -20; v <= 40; ++v) {
    if (hm::step_index_of(hm::normalize_step_percent(v)) < 0) all_valid = false;
  }
  CHECK(all_valid, "归一后恒为合法档");

  CHECK(hm::step_index_of(10) == 3, "档位下标反查 10");
  CHECK(hm::step_index_of(3) == -1, "非法档反查返回 -1");
  CHECK(hm::step_option_at(2) == 5, "下标 → 百分比");
  CHECK(hm::step_option_at(-1) == hm::kDefaultStepPercent, "越界下标退默认档");
  CHECK(hm::step_option_at(hm::kStepOptionCount) == hm::kDefaultStepPercent, "越界下标退默认档");

  // 出厂步进钉死为最小档 1%（3.17.1 起）。这里必须显式断言而不是只靠 step_option_at 的
  // 越界退默认——那两条用例换任何默认值都照样通过，钉不住「默认就是 1%」这件事。
  CHECK(hm::kDefaultStepPercent == 1, "出厂步进 = 1%");
  CHECK(hm::step_index_of(hm::kDefaultStepPercent) == 0, "出厂步进就是四档里的第 0 格");
}

// ───────────────────────── 命中判定 ─────────────────────────

void test_matches() {
  const Binding wheel_up{hm::kModAlt, Trigger::WheelUp, 0};

  CHECK(hm::matches_wheel(wheel_up, hm::kModAlt, 120), "Alt + 滚轮上 命中");
  CHECK(hm::matches_wheel(wheel_up, hm::kModAlt, 1), "Alt + 滚轮上（小 delta）命中");
  CHECK(!hm::matches_wheel(wheel_up, hm::kModAlt, -120), "Alt + 滚轮下 不命中上");
  CHECK(!hm::matches_wheel(wheel_up, 0, 120), "无修饰键不命中 Alt 绑定");
  CHECK(!hm::matches_wheel(wheel_up, hm::kModAlt | hm::kModCtrl, 120), "多按了 Ctrl 不命中");
  CHECK(!hm::matches_wheel(wheel_up, hm::kModAlt, 0), "wheel_sign 为 0 不命中");

  // 绑定是「无修饰键 + 滚轮」时，只有恰好无修饰键才命中（不会吃掉 Alt+滚轮）
  const Binding bare{0, Trigger::WheelUp, 0};
  CHECK(hm::matches_wheel(bare, 0, 120), "裸滚轮绑定：无修饰键命中");
  CHECK(!hm::matches_wheel(bare, hm::kModAlt, 120), "裸滚轮绑定：按住 Alt 不命中");

  // 高位噪声不影响判定（钩子里的 mods 已位与过，这里再确认一次不会误命中）
  CHECK(hm::matches_wheel(wheel_up, static_cast<uint8_t>(hm::kModAlt | 0xF0), 120),
        "mods 高位被掩掉后仍命中");

  const Binding key_chord{hm::kModCtrl | hm::kModShift, Trigger::Key, 'K'};
  CHECK(hm::matches_key(key_chord, hm::kModCtrl | hm::kModShift, 'K'), "Ctrl+Shift+K 命中");
  CHECK(!hm::matches_key(key_chord, hm::kModCtrl, 'K'), "少按一个修饰键不命中");
  CHECK(!hm::matches_key(key_chord, hm::kModCtrl | hm::kModShift, 'J'), "主键不同不命中");
  CHECK(!hm::matches_key(key_chord, hm::kModCtrl | hm::kModShift, hm::kVkControl),
        "修饰键本身不作为主键命中");
  CHECK(!hm::matches_key(wheel_up, hm::kModAlt, 'K'), "滚轮类绑定不会被按键命中");
  CHECK(!hm::matches_wheel(key_chord, hm::kModCtrl | hm::kModShift, 120),
        "按键类绑定不会被滚轮命中");

  CHECK(hm::is_modifier_vk(hm::kVkShift) && hm::is_modifier_vk(hm::kVkControl) &&
            hm::is_modifier_vk(hm::kVkMenu) && hm::is_modifier_vk(hm::kVkLWin) &&
            hm::is_modifier_vk(hm::kVkRWin),
        "五个修饰键都被识别");
  CHECK(!hm::is_modifier_vk('A') && !hm::is_modifier_vk(hm::kVkSpace),
        "普通键不被误判为修饰键");
}

// 诊断日志闸门（3.40.10）：只对已配置键盘绑定的主键记一行，不能按「带修饰键就记」
// —— 那会把 Ctrl+C / Ctrl+V 也记下来，每次 append 都落盘。
void test_diagnostic_candidate() {
  Binding bindings[hm::kActionCount]{};
  bindings[4] = Binding{hm::kModAlt, Trigger::Key, '1'};       // 截图 Alt+1
  bindings[0] = Binding{hm::kModAlt, Trigger::WheelUp, 0};     // 滚轮类不参与

  CHECK(hm::key_is_diagnostic_candidate(bindings, '1'), "已配置的主键进入诊断日志");
  CHECK(!hm::key_is_diagnostic_candidate(bindings, '2'), "未配置的主键不记日志");
  CHECK(!hm::key_is_diagnostic_candidate(bindings, 'C'), "普通 Ctrl+C 不记日志");
  CHECK(!hm::key_is_diagnostic_candidate(bindings, hm::kVkControl), "修饰键不记日志");

  // 修饰键状态不对（采样被 UIPI 屏蔽等）正是要排查的现场：只看主键，不看当前 mods。
  bindings[4] = Binding{hm::kModAlt, Trigger::Key, '1'};
  CHECK(hm::key_is_diagnostic_candidate(bindings, '1'),
        "主键匹配时不要求当前修饰键状态（否则丢诊断现场）");
}

// ───────────────────────── 滚轮增量提取（3.16.0 缺陷 B 的回归网）─────────────────
//
// 这一组是为钉死一个真实缺陷加的：`GET_WHEEL_DELTA_WPARAM` 返回无符号 WORD，
// 外面套static_cast<int> 是**零扩展**，滚轮下的 -120（0xFF88）会变成 65416（正数），
// 于是「Alt + 滚轮下」被判成滚轮上 —— 按下音量下调反而变大。
// 那个 bug 之所以能进版本，只因为「位提取」这一步在 windows.h 里、测不到。
void test_wheel_delta() {
  // 典型值：WHEEL_DELTA = 120。mouseData 的高 16 位是增量，低 16 位是按键状态位。
  CHECK(hm::signed_wheel_delta(0x00780000u) == 120, "滚轮上 +120");
  CHECK(hm::signed_wheel_delta(0xFF880000u) == -120, "滚轮下 -120（关键回归：不得变成 65416）");
  CHECK(hm::signed_wheel_delta(0x00000000u) == 0, "无增量 -> 0");
  CHECK(hm::signed_wheel_delta(0x80000000u) == -32768, "恰为 0x8000 的极小值按 -32768 解释");
  CHECK(hm::signed_wheel_delta(0x7FFFFFFFu) == 32767, "恰为 0x7FFF 的极大值按 32767 解释");

  // 低 16 位的按键状态位不得影响增量（横向滚动 / 按住左键滚轮时它是脏的）
  CHECK(hm::signed_wheel_delta(0xFF880001u) == -120, "低 16位有脏位时增量仍正确");
  CHECK(hm::signed_wheel_delta(0x00780001u) == 120, "低 16 位有脏位时上滚增量仍正确");

  // 高精度触控板一格可能给 ±240（某些设备做1:1 或 1:2.4缩放），符号必须照样对。
// -240 的 16 位补码是 0xFF10（= 65536 - 240），不是 0xFFF0。
  CHECK(hm::signed_wheel_delta(0x00F00000u) == 240, "大增量上滚");
  CHECK(hm::signed_wheel_delta(0xFF100000u) == -240, "大增量下滚");
}

// 端到端：从原始 mouseData 位模式一路走到「命中哪条绑定」—— 运行期的真实路径。
// 单独测 signed_wheel_delta 会漏掉「提取对了但判定用错语义」这类拼接错误。
void test_wheel_end_to_end() {
  const Binding up{hm::kModAlt, Trigger::WheelUp, 0};
  const Binding down{hm::kModAlt, Trigger::WheelDown, 0};
  const uint8_t alt = hm::kModAlt;

  CHECK(hm::matches_wheel(up, alt, hm::signed_wheel_delta(0x00780000u)),
        "端到端：Alt + 滚轮上（0x00780000）命中上调");
  CHECK(hm::matches_wheel(down, alt, hm::signed_wheel_delta(0xFF880000u)),
        "端到端：Alt + 滚轮下（0xFF880000）命中下调");
  // 这两条是缺陷 B 的正面判据：方向反了它们必然失败
  CHECK(!hm::matches_wheel(up, alt, hm::signed_wheel_delta(0xFF880000u)),
        "端到端：滚轮下不命中上调（方向没反）");
  CHECK(!hm::matches_wheel(down, alt, hm::signed_wheel_delta(0x00780000u)),
        "端到端：滚轮上不命中下调（方向没反）");

  // 经pack / unpack 往返（运行期生效值就是以 uint32_t 存进原子的）
  const uint32_t packed_down = hm::pack(down);
  CHECK(hm::matches_wheel(hm::unpack(packed_down), alt, hm::signed_wheel_delta(0xFF880000u)),
        "打包往返后仍能命中下调");
  CHECK(!hm::matches_wheel(hm::unpack(packed_down), alt, hm::signed_wheel_delta(0x00780000u)),
        "打包往返后方向仍然没反");
}

// ───────────────────────── 冲突检测 ─────────────────────────

void test_conflict() {
  Binding bindings[hm::kActionCount];
  hm::default_bindings(bindings);

  // 默认配置自身不得有冲突（否则「恢复默认」一键就能造出一个自相矛盾的状态）
  for (int i = 0; i < hm::kActionCount; ++i) {
    CHECK(hm::find_conflict(bindings, bindings[i], i) == hm::kNoConflict,
          "默认配置不自冲突");
  }

  // 与另一动作重复
  CHECK(hm::find_conflict(bindings, Binding{hm::kModAlt, Trigger::WheelUp, 0},
                          static_cast<int>(Action::VolumeDown)) ==
            static_cast<int>(Action::VolumeUp),
        "检出与音量上调重复");

  // 自己不算冲突（重录同一条绑定必须允许）
  CHECK(hm::find_conflict(bindings, bindings[static_cast<int>(Action::VolumeUp)],
                          static_cast<int>(Action::VolumeUp)) == hm::kNoConflict,
        "自己不与自己冲突");

  // 未设置永不冲突（否则四个都「未设置」的用户会被告知「重复」）
  CHECK(hm::find_conflict(bindings, Binding{}, 0) == hm::kNoConflict, "未设置不冲突");

  // 滚轮上/下 是两条不同绑定：Alt+滚轮下 与出厂的「音量下调」冲突，但与「音量上调」不冲突。
  CHECK(hm::find_conflict(bindings, Binding{hm::kModAlt, Trigger::WheelDown, 0},
                          static_cast<int>(Action::BrightnessUp)) ==
            static_cast<int>(Action::VolumeDown),
        "Alt+滚轮下 检出与音量下调重复");
  CHECK(hm::find_conflict(bindings, Binding{hm::kModAlt, Trigger::WheelUp, 0},
                          static_cast<int>(Action::VolumeDown)) ==
            static_cast<int>(Action::VolumeUp),
        "Alt+滚轮上 检出与音量上调重复（方向不能混）");
  // 触发器不同（键盘 vs 滚轮）不冲突
  CHECK(hm::find_conflict(bindings, Binding{hm::kModAlt, Trigger::Key, 'K'},
                          static_cast<int>(Action::VolumeUp)) == hm::kNoConflict,
        "键盘触发与滚轮触发不冲突");

  // 与软件内置快捷键
  CHECK(hm::is_reserved_chord(Binding{hm::kModCtrl, Trigger::Key, '3'}), "Ctrl+3 是保留键位");
  CHECK(hm::is_reserved_chord(Binding{hm::kModCtrl, Trigger::Key, 'N'}), "Ctrl+N 是保留键位");
  CHECK(!hm::is_reserved_chord(Binding{hm::kModCtrl, Trigger::Key, '7'}),
        "Ctrl+7 不是保留键位");
  CHECK(!hm::is_reserved_chord(Binding{hm::kModCtrl | hm::kModShift, Trigger::Key, 'N'}),
        "Ctrl+Shift+N 不是保留键位");
  CHECK(!hm::is_reserved_chord(Binding{hm::kModAlt, Trigger::WheelUp, 0}),
        "滚轮类不是保留键位");
  CHECK(hm::find_conflict(bindings, Binding{hm::kModCtrl, Trigger::Key, 'N'}, 0) ==
            hm::kReservedConflict,
        "Ctrl+N 判为保留键位冲突");

  // 冲突提示文案
  CHECK_STR(hm::conflict_message(hm::kNoConflict), "", "无冲突时没有提示文案");
  CHECK_STR(hm::conflict_message(hm::kReservedConflict),
            "与软件内置快捷键（Ctrl+1..6 / Ctrl+N）重复", "保留键位的提示文案");
  CHECK_STR(hm::conflict_message(static_cast<int>(Action::BrightnessDown)), "与「亮度下调」重复",
            "动作冲突的提示文案");
  CHECK(!hm::conflict_message(99).empty(), "越界冲突值也有兜底文案（不返回空串）");
}

// ───────────────────────── 默认配置 ─────────────────────────

void test_default_config() {
  Binding bindings[hm::kActionCount];
  hm::default_bindings(bindings);

  CHECK((bindings[static_cast<int>(Action::VolumeUp)] ==
         Binding{hm::kModAlt, Trigger::WheelUp, 0}),
        "默认：音量上调 = Alt + 滚轮上");
  CHECK((bindings[static_cast<int>(Action::VolumeDown)] ==
         Binding{hm::kModAlt, Trigger::WheelDown, 0}),
        "默认：音量下调 = Alt + 滚轮下");
  CHECK(bindings[static_cast<int>(Action::BrightnessUp)].trigger == Trigger::None,
        "默认：亮度上调未设置");
  CHECK(bindings[static_cast<int>(Action::BrightnessDown)].trigger == Trigger::None,
        "默认：亮度下调未设置");
  CHECK(!hm::kDefaultEnabled, "默认整组开关是关闭的");

  // 动作 ↔ 配置键一一对应且互不重复（否则四个动作会写进同一个键）
  bool keys_unique = true;
  for (int i = 0; i < hm::kActionCount; ++i) {
    for (int j = i + 1; j < hm::kActionCount; ++j) {
      if (std::string(hm::action_config_key(static_cast<Action>(i))) ==
          std::string(hm::action_config_key(static_cast<Action>(j)))) {
        keys_unique = false;
      }
    }
  }
  CHECK(keys_unique, "四个动作的配置键互不相同");
  CHECK_STR(hm::action_config_key(Action::VolumeUp), "hotkeyVolumeUp", "音量上调的配置键");
  CHECK_STR(hm::action_config_key(Action::BrightnessDown), "hotkeyBrightnessDown",
            "亮度下调的配置键");

  // 触发器 ↔ 分段控件下标往返
  bool trig_roundtrip = true;
  for (int i = 0; i <= 2; ++i) {
    if (hm::trigger_index(hm::trigger_at(i)) != i) trig_roundtrip = false;
  }
  CHECK(trig_roundtrip, "触发器下标往返");
  CHECK_STR(hm::trigger_label(Trigger::WheelUp), "滚轮上", "触发器文案：滚轮上");
  CHECK_STR(hm::trigger_label(Trigger::WheelDown), "滚轮下", "触发器文案：滚轮下");
  CHECK_STR(hm::trigger_label(Trigger::Key), "键盘", "触发器文案：键盘");
  CHECK_STR(hm::action_label(Action::VolumeUp), "音量上调", "动作文案：音量上调");
  CHECK_STR(hm::action_label(Action::BrightnessDown), "亮度下调", "动作文案：亮度下调");

  // 录制提示的两个来源：按住修饰键时的实时文案 / 还没按住时的引导文案。
  // 两者必须**不同** —— 录滚轮是要「松开」，录键盘是「按下」，写成同一句会让用户卡住。
  CHECK_STR(hm::mods_label(hm::kModAlt), "Alt", "mods 文案：Alt");
  CHECK_STR(hm::mods_label(hm::kModCtrl | hm::kModShift), "Ctrl+Shift", "mods 文案：Ctrl+Shift");
  CHECK(hm::mods_label(0).empty(), "mods 为空时文案为空串（调用方据此走引导分支）");
  CHECK(std::string(hm::recording_hint(Trigger::Key)) !=
            std::string(hm::recording_hint(Trigger::WheelUp)),
        "键盘与滚轮的录制引导文案不同");
  CHECK(std::string(hm::recording_hint(Trigger::WheelUp)).find("松开") != std::string::npos,
        "滚轮录制引导说的是「松开」");
  CHECK(std::string(hm::recording_hint(Trigger::Key)).find("按下") != std::string::npos,
        "键盘录制引导说的是「按下」");
}

}  // namespace

// hotkey_math.h 为了让单测不必拖 <windows.h>，自己定义了一份 VK 常量。
// 两份定义漂移的表现是「用户按下 Alt 录不进、设置页却显示 Alt」—— 从界面上极难看出，
// 所以在这里用 Win32 的真值把它钉死（本测试是唯一同时能看到两者的翻译单元）。
static_assert(hotkey_math::kVkBack == VK_BACK, "VK_BACK");
static_assert(hotkey_math::kVkTab == VK_TAB, "VK_TAB");
static_assert(hotkey_math::kVkEnter == VK_RETURN, "VK_RETURN");
static_assert(hotkey_math::kVkShift == VK_SHIFT, "VK_SHIFT");
static_assert(hotkey_math::kVkControl == VK_CONTROL, "VK_CONTROL");
static_assert(hotkey_math::kVkMenu == VK_MENU, "VK_MENU");
static_assert(hotkey_math::kVkPause == VK_PAUSE, "VK_PAUSE");
static_assert(hotkey_math::kVkCapsLock == VK_CAPITAL, "VK_CAPITAL");
static_assert(hotkey_math::kVkEscape == VK_ESCAPE, "VK_ESCAPE");
static_assert(hotkey_math::kVkSpace == VK_SPACE, "VK_SPACE");
static_assert(hotkey_math::kVkPageUp == VK_PRIOR, "VK_PRIOR");
static_assert(hotkey_math::kVkPageDown == VK_NEXT, "VK_NEXT");
static_assert(hotkey_math::kVkEnd == VK_END, "VK_END");
static_assert(hotkey_math::kVkHome == VK_HOME, "VK_HOME");
static_assert(hotkey_math::kVkLeft == VK_LEFT, "VK_LEFT");
static_assert(hotkey_math::kVkUp == VK_UP, "VK_UP");
static_assert(hotkey_math::kVkRight == VK_RIGHT, "VK_RIGHT");
static_assert(hotkey_math::kVkDown == VK_DOWN, "VK_DOWN");
static_assert(hotkey_math::kVkPrintScreen == VK_SNAPSHOT, "VK_SNAPSHOT");
static_assert(hotkey_math::kVkInsert == VK_INSERT, "VK_INSERT");
static_assert(hotkey_math::kVkDelete == VK_DELETE, "VK_DELETE");
static_assert(hotkey_math::kVkLWin == VK_LWIN, "VK_LWIN");
static_assert(hotkey_math::kVkRWin == VK_RWIN, "VK_RWIN");
static_assert(hotkey_math::kVkNumLock == VK_NUMLOCK, "VK_NUMLOCK");
static_assert(hotkey_math::kVkScrollLock == VK_SCROLL, "VK_SCROLL");
static_assert(hotkey_math::kVkDigit0 == '0' && hotkey_math::kVkDigit9 == '9', "数字 VK");
static_assert(hotkey_math::kVkKeyA == 'A' && hotkey_math::kVkKeyZ == 'Z', "字母 VK");
static_assert(hotkey_math::kVkF1 == VK_F1 && hotkey_math::kVkF12 == VK_F12, "F 键 VK");

int main() {
  test_normalize();
  test_pack_unpack();
  test_parse_chord();
  test_format_roundtrip();
  test_step_percent();
  test_matches();
  test_diagnostic_candidate();
  test_wheel_delta();
  test_wheel_end_to_end();
  test_conflict();
  test_default_config();
  if (g_fail == 0) {
    std::printf("\n全部热键数学测试通过\n");
    return 0;
  }
  std::printf("\n%d 项热键数学测试失败\n", g_fail);
  return 1;
}
