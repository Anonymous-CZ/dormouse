// 全局热键（音量 / 亮度快捷键，3.16.0）的纯逻辑：绑定（和弦）的表示、解析与格式化、
// 命中判定、冲突检测与步进档位。
//
// 与 slider_math.h / sound_lock_math.h 同一约定：刻意不 include <windows.h>、不依赖
// Win32 / GDI+ / GUI 状态，因此「设置页显示什么」「配置文件写什么」「钩子线程比对什么」
// 三处共用同一份实现，并由 test_hotkey_math 独立链接回归。
//
// 本头里出现的少量 VK 常量是**自己定义的**（为了让单测不必拖 windows.h）。
// 它们与 Win32 的 VK_* 的同一性由 test_hotkey_math.cpp 里的 static_assert 钉死 ——
// 两份定义漂移的表现是「用户按下 Alt 录不进、显示却是 Alt」，极难从界面上看出来。
//
// 三条不能破的语义（改之前先想清楚）：
//  1) Action 的取值**就是** bindings 数组的下标（同时也是钩子回投 PostMessage 的 wParam）。
//     刻意不给它加None = 0 哨兵：加了之后每一处「动作 ↔ 下标 ↔ 命令号」都要带一个偏移，
//     那正是 ui_ids.h 里记过的「下标偏移悄悄失效」那类事故。
//  2) 绑定的相等性是**严格逐字段**比较（mods + trigger + key_vk）。因此任何构造都必须先过
//     normalize()：滚轮类绑定的主键恒为 0 —— 否则同一条绑定的两份副本可能因为一个
//     残留 key_vk 不相等，表现为「设置页显示已绑定，但钩子永远匹不上」。
//  3) 「未设置」只有一个表示：trigger == Trigger::None。它不参与冲突检测（两个动作都没设置
//     显然不是冲突），也不带主键。
#pragma once

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace hotkey_math {

// ───────────────────────── 动作与触发器 ─────────────────────────

// 八个可绑定动作。**取值即 bindings 数组下标**，不要插入哨兵值。
//
// 前四个是音量 / 亮度（3.16.0），后四个是截图（3.23.0）。刻意**共用一个枚举**：
// 钩子只认识「动作下标」，录制、冲突检测、原子量生效值、装钩差量这一整套都是
// 与动作语义无关的通用机制 —— 分两套会立刻出现「截图热键不参与冲突检测」。
enum class Action {
  VolumeUp = 0,
  VolumeDown = 1,
  BrightnessUp = 2,
  BrightnessDown = 3,
  Screenshot = 4,
  QuickCapture = 5,
  PinClipboard = 6,
  TogglePins = 7
};
inline constexpr int kActionCount = 8;

// 音量页 / 显示页展示的「音量与亮度」动作数（前四个）。截图动作在「截图」页展示，
// 但录制 / 冲突检测与它们完全共用同一套行命令编码（行号 = 动作下标）。
inline constexpr int kVolumeActionCount = 4;

// 触发方式：滚轮上 /滚轮下 / 键盘按键 / 未设置。
enum class Trigger { None = 0, WheelUp = 1, WheelDown = 2, Key = 3 };

// 修饰键位掩码。低 4 位，因此 pack/unpack 只需一个 uint32_t 就能装下一条绑定。
inline constexpr uint8_t kModCtrl = 1 << 0;
inline constexpr uint8_t kModAlt = 1 << 1;
inline constexpr uint8_t kModShift = 1 << 2;
inline constexpr uint8_t kModWin = 1 << 3;
inline constexpr uint8_t kModMask = 0x0F;

// 本头自带的 VK 常量（见文件头「与 Win32 的同一性由 static_assert 钉死」）。
inline constexpr int kVkBack = 0x08;
inline constexpr int kVkTab = 0x09;
inline constexpr int kVkEnter = 0x0D;
inline constexpr int kVkShift = 0x10;
inline constexpr int kVkControl = 0x11;
inline constexpr int kVkMenu = 0x12;  // Alt
inline constexpr int kVkPause = 0x13;
inline constexpr int kVkCapsLock = 0x14;
inline constexpr int kVkEscape = 0x1B;
inline constexpr int kVkSpace = 0x20;
inline constexpr int kVkPageUp = 0x21;
inline constexpr int kVkPageDown = 0x22;
inline constexpr int kVkEnd = 0x23;
inline constexpr int kVkHome = 0x24;
inline constexpr int kVkLeft = 0x25;
inline constexpr int kVkUp = 0x26;
inline constexpr int kVkRight = 0x27;
inline constexpr int kVkDown = 0x28;
inline constexpr int kVkPrintScreen = 0x2C;  // Win32 里叫 VK_SNAPSHOT；0x2A 是 VK_PRINT（另一个键）
inline constexpr int kVkInsert = 0x2D;
inline constexpr int kVkDelete = 0x2E;
inline constexpr int kVkLWin = 0x5B;
inline constexpr int kVkRWin = 0x5C;
inline constexpr int kVkNumLock = 0x90;
inline constexpr int kVkScrollLock = 0x91;
// 数字与字母：'0'..'9' = 0x30..0x39，'A'..'Z' = 0x41..0x5A（Win32 虚拟键码就是大写字母）。
inline constexpr int kVkDigit0 = 0x30;
inline constexpr int kVkDigit9 = 0x39;
inline constexpr int kVkKeyA = 0x41;
inline constexpr int kVkKeyZ = 0x5A;
inline constexpr int kVkF1 = 0x70;
inline constexpr int kVkF12 = 0x7B;

// 一条绑定（修饰键 + 触发器 + 可选主键）。
//
// 类型名刻意**不叫 Chord**：wingdi.h 里有一个 Win32 API 就叫 `Chord`（BOOL Chord(HDC,...)），
// 而本工程所有 GUI 翻译单元都包含 <windows.h>。同名类型撞上一个Win32 函数名，会在
// 「using namespace hotkey_math」或 ADL 场景下直接编译报「不明确的符号」——名字是廉价
// 资源，歧义不是。
struct Binding {
  uint8_t mods = 0;                  // kModXxx 的按位或
  Trigger trigger = Trigger::None;   // 触发方式
  int key_vk = 0;                    // 主键虚拟键码（仅 Trigger::Key 有效）

  bool is_set() const { return trigger != Trigger::None; }

  // 严格逐字段相等（规范化之后即语义相等，见文件头语义 2）。
  bool operator==(const Binding& other) const {
    return mods == other.mods && trigger == other.trigger && key_vk == other.key_vk;
  }
  bool operator!=(const Binding& other) const { return !(*this == other); }
};

// 规范化：mods 掩掉高位（手改配置可能塞进 bit4 以上），trigger 越界退 None，
// 非按键类绑定的主键清零。**任何构造之后都要过一遍**，否则严格相等会失效。
//
// 另有一条**安全规则**：按键类绑定必须至少带一个修饰键，否则退成「未设置」。
// 这不是洁癖：裸键绑定的运行期语义是「吞掉系统里该键的每一次按下」（钩子命中就返回 1，
// 不再往下传），那会让用户在自己都没意识到的情况下失去某个键 —— 而这个状态只需要
// 手改一行配置（或一次误录）就能造出来。退成「未设置」是最保守也最容易解释的处理。
inline void normalize(Binding& c) {
  c.mods = static_cast<uint8_t>(c.mods & kModMask);
  const int t = static_cast<int>(c.trigger);
  if (t < 0 || t > static_cast<int>(Trigger::Key)) {
    c.trigger = Trigger::None;
  }
  if (c.trigger != Trigger::Key) {
    c.key_vk = 0;
    return;
  }
  if (c.key_vk <= 0 || c.key_vk > 0xFF || c.mods == 0) {
    // 越界主键 / 裸键（无修饰键）一律退成「未设置」：宁可不绑，也不要绑一个
    // 永远按不出来、或按出来就吞掉全系统该键的绑定。
    c.trigger = Trigger::None;
    c.key_vk = 0;
  }
}

// 打包成 uint32_t：mods 占 bits 0..3，trigger 占 4..7，主键码占 8..15。
// 钩子线程一次性读走整条（4 个 uint32_t 原子量），因此不必逐字段读、也不必加锁。
inline uint32_t pack(const Binding& c) {
  return static_cast<uint32_t>(c.mods & kModMask) |
         (static_cast<uint32_t>(c.trigger) << 4) |
         (static_cast<uint32_t>(c.key_vk & 0xFF) << 8);
}

inline Binding unpack(uint32_t v) {
  Binding c;
  c.mods = static_cast<uint8_t>(v & kModMask);
  c.trigger = static_cast<Trigger>((v >> 4) & 0x0F);
  c.key_vk = static_cast<int>((v >> 8) & 0xFF);
  normalize(c);
  return c;
}

// ───────────────────────── 修饰键判定 ─────────────────────────

// 是否是「只作修饰、不单独成键」的按键。录制与运行期都靠它把 Ctrl/Alt/Shift/Win 排除掉
// （否则 Ctrl+K 会被录成「先按 Ctrl、再按 K」两次输入而永远录不成）。
inline bool is_modifier_vk(int vk) {
  return vk == kVkShift || vk == kVkControl || vk == kVkMenu || vk == kVkLWin || vk == kVkRWin;
}

// ───────────────────────── 步进档位 ─────────────────────────

// 每格滚轮的步进（音量与亮度共用一个配置项）。刻意只给四档而不是让用户填任意整数：
// 填 3 会让分段控件没有任何一格被选中，而「没有选中」看起来像「设置没生效」。
inline constexpr int kStepOptions[] = {1, 2, 5, 10};
inline constexpr int kStepOptionCount = 4;

// 出厂步进取最小档 1%。热键是「按一下就微调」的操作：一格 1% 时 OSD 上的百分比
// 肉眼可辨（1 格 = 1 个百分点），用户能停在想要的刻度上；一格 5% 则容易一按就过头，
// 回头再按回来又更粗。嫌慢的人自己在设置里切到 2 / 5 / 10%，四档仍都在。
// 注意这是**缺键时的退默认**——配置里写过 hotkeyStepPercent 的老用户保持自己存的值，不被改写。
inline constexpr int kDefaultStepPercent = 1;

// 任意整数 → 最近的可选档位。**不是简单夹紧**：夹紧会让 3 变成 3（仍是非法档），
// 而「最近档」保证返回值恒为合法档 —— 配置文件被手改坏也不会得到非法状态。
// 四档两两中点都是 .5（1.5 / 3.5 / 7.5），因此整数输入不会产生平手，最近档唯一。
inline int normalize_step_percent(int percent) {
  int best = kStepOptions[0];
  int best_gap = (percent > best) ? (percent - best) : (best - percent);
  for (int i = 1; i < kStepOptionCount; ++i) {
    const int v = kStepOptions[i];
    const int gap = (percent > v) ? (percent - v) : (v - percent);
    if (gap < best_gap) {
      best_gap = gap;
      best = v;
    }
  }
  return best;
}

// 百分比 → 分段控件下标；非法档返回 -1（调用方据此判定「读到脏值」，正常路径不该命中）。
inline int step_index_of(int percent) {
  for (int i = 0; i < kStepOptionCount; ++i) {
    if (kStepOptions[i] == percent) return i;
  }
  return -1;
}

// 下标 → 百分比；越界退默认档（读不到不存在的档位会让参数取到随机值）。
inline int step_option_at(int index) {
  if (index < 0 || index >= kStepOptionCount) return kDefaultStepPercent;
  return kStepOptions[index];
}

// ───────────────────────── 名称 ↔ 绑定 ─────────────────────────

// 有名字的非字符键。名称全部小写（parse 时统一转小写，格式化时也输出小写，
// 这样配置文件里的键与 parse 的输入同形，肉眼可对照）。
struct NamedKey {
  const char* name;
  int vk;
};

inline const NamedKey* named_key_table(int& count) {
  static const NamedKey kTable[] = {
      {"space", kVkSpace},        {"tab", kVkTab},
      {"enter", kVkEnter},        {"esc", kVkEscape},
      {"backspace", kVkBack},     {"delete", kVkDelete},
      {"insert", kVkInsert},      {"home", kVkHome},
      {"end", kVkEnd},            {"pageup", kVkPageUp},
      {"pagedown", kVkPageDown},  {"up", kVkUp},
      {"down", kVkDown},          {"left", kVkLeft},
      {"right", kVkRight},        {"capslock", kVkCapsLock},
      {"numlock", kVkNumLock},    {"scrolllock", kVkScrollLock},
      {"pause", kVkPause},        {"printscreen", kVkPrintScreen},
      {"f1", kVkF1},              {"f2", kVkF1 + 1},
      {"f3", kVkF1 + 2},          {"f4", kVkF1 + 3},
      {"f5", kVkF1 + 4},          {"f6", kVkF1 + 5},
      {"f7", kVkF1 + 6},          {"f8", kVkF1 + 7},
      {"f9", kVkF1 + 8},          {"f10", kVkF1 + 9},
      {"f11", kVkF1 + 10},        {"f12", kVkF1 + 11},
  };
  count = static_cast<int>(sizeof(kTable) / sizeof(kTable[0]));
  return kTable;
}

// 单个字符 → VK（a..z / 0..9）。其余字符（含所有非 ASCII）一律返回 0：虚拟键码没有
// 「字符」这个概念，硬编码一张 Unicode→VK 表既做不到全覆盖也必然漂移。
inline int vk_from_char(char c) {
  if (c >= 'a' && c <= 'z') return kVkKeyA + (c - 'a');
  if (c >= '0' && c <= '9') return kVkDigit0 + (c - '0');
  return 0;
}

// VK → 单个字符（仅 a..z / 0..9 可还原）。返回 '\0' 表示不可还原。
inline char char_from_vk(int vk) {
  if (vk >= 'A' && vk <= 'Z') return static_cast<char>(vk - 'A' + 'a');
  if (vk >= '0' && vk <= '9') return static_cast<char>(vk);
  return '\0';
}

inline std::string to_lower(std::string s) {
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

inline std::string trim(const std::string& s) {
  std::size_t b = 0;
  std::size_t e = s.size();
  const auto is_space = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
  while (b < e && is_space(s[b])) ++b;
  while (e > b && is_space(s[e - 1])) --e;
  return s.substr(b, e - b);
}

// 按 '+' 切分并逐段规范化（空段保留 —— 「alt+」这种尾随分隔符必须能被识别成非法）。
inline std::vector<std::string> split_chord(const std::string& s) {
  std::vector<std::string> out;
  std::size_t start = 0;
  while (true) {
    const std::size_t pos = s.find('+', start);
    if (pos == std::string::npos) {
      out.push_back(trim(s.substr(start)));
      break;
    }
    out.push_back(trim(s.substr(start, pos - start)));
    start = pos + 1;
  }
  return out;
}

// 单个词 → 修饰键位（0 = 不是修饰键）。名称同 Win32 习惯：ctrl / alt / shift / win。
inline uint8_t mod_from_word(const std::string& w) {
  if (w == "ctrl" || w == "control") return kModCtrl;
  if (w == "alt") return kModAlt;
  if (w == "shift") return kModShift;
  if (w == "win" || w == "windows" || w == "meta") return kModWin;
  return 0;
}

// 单个词 → 主键 VK（0 = 不认识）。
inline int vk_from_word(const std::string& w) {
  if (w.empty()) return 0;
  // 单字符：a..z / 0..9
  if (w.size() == 1) return vk_from_char(w[0]);
  int count = 0;
  const NamedKey* table = named_key_table(count);
  for (int i = 0; i < count; ++i) {
    if (w == table[i].name) return table[i].vk;
  }
  return 0;
}

// 主键 VK → 规范名（a..z / 0..9 直接给字符，其余查表；查不到返回空串）。
inline std::string word_from_vk(int vk) {
  const char c = char_from_vk(vk);
  if (c != '\0') return std::string(1, c);
  int count = 0;
  const NamedKey* table = named_key_table(count);
  for (int i = 0; i < count; ++i) {
    if (table[i].vk == vk) return table[i].name;
  }
  return std::string();
}

// 单个词 → 触发器（Trigger::None = 不是触发器词）。
inline Trigger trigger_from_word(const std::string& w) {
  if (w == "wheel_up" || w == "wheelup") return Trigger::WheelUp;
  if (w == "wheel_down" || w == "wheeldown") return Trigger::WheelDown;
  if (w == "key") return Trigger::Key;
  return Trigger::None;
}

// 触发器 → 配置键片段。Trigger::Key 刻意写成 "key"（主键单独解析），这样配置串永远是
// 「若干修饰键 + 一个触发器 + 可选主键」，结构固定，解析只需走一遍。
inline const char* trigger_word(Trigger t) {
  switch (t) {
    case Trigger::WheelUp:
      return "wheel_up";
    case Trigger::WheelDown:
      return "wheel_down";
    case Trigger::Key:
      return "key";
    case Trigger::None:
    default:
      return "none";
  }
}

// ───────────────────────── 解析 / 格式化 ─────────────────────────

// 配置串 → 绑定。接受（大小写不敏感、'+' 前后可带空格、修饰键顺序任意）：
//   "alt+wheel_up" / "shift+ctrl + wheel_down" / "ctrl+shift+k" / "alt+F5"
// 出现**主键却没有触发器词**时按 Trigger::Key 处理（"ctrl+shift+k" 即键盘触发），
// 这样手改配置时不必记住binding_to_key 之外的额外约定；显式写 "key" 也照样接受。
// 空串或 "none" → 未设置（返回 true，这是「显式不绑定」的合法写法）。
// 出现未知词、重复的修饰键、只有修饰键没有触发器 → 返回 false，
// 调用方按「退默认」处理（与 settings_host 读其它脏配置同一策略）。
inline bool parse_chord(const std::string& raw, Binding& out) {
  out = Binding{};
  const std::string s = trim(raw);
  if (s.empty()) return true;  // 空 = 未设置

  const std::vector<std::string> tokens = split_chord(to_lower(s));
  uint8_t mods = 0;
  Trigger trigger = Trigger::None;
  int key_vk = 0;
  bool has_trigger = false;
  bool has_key = false;

  for (const std::string& token : tokens) {
    if (token.empty()) return false;  // "alt+" / "++k"：分隔符位置非法
    if (token == "none") {
      // "none" 只能单独出现（"alt+none" 是自相矛盾的）。
      return tokens.size() == 1;
    }
    const uint8_t mod = mod_from_word(token);
    if (mod != 0) {
      if ((mods & mod) != 0) return false;  // "ctrl+ctrl"：重复
      mods = static_cast<uint8_t>(mods | mod);
      continue;
    }
    const Trigger t = trigger_from_word(token);
    if (t == Trigger::None) {
      // 不是修饰键也不是触发器 → 只能是主键
      const int vk = vk_from_word(token);
      if (vk == 0 || has_key || is_modifier_vk(vk)) return false;
      key_vk = vk;
      has_key = true;
      continue;
    }
    if (has_trigger) return false;  // 两个触发器
    trigger = t;
    has_trigger = true;
  }

  // 有主键却没有触发器词 → 隐式键盘触发（让 "ctrl+shift+k" 这种最自然的写法直接可用）。
  // has_trigger 必须一并置位：下面的存在性判定读的是它，只改 trigger 会让这条配置被拒。
  if (!has_trigger && has_key) {
    trigger = Trigger::Key;
    has_trigger = true;
  }
  if (!has_trigger) {
    // 只有修饰键（"alt"）无从表达「Alt 到底是滚轮上还是滚轮下」—— 界面必须让用户先选
    // 触发方式（滚轮上 / 滚轮下 / 键盘）。宁可不接受，也不要猜一个触发方向。
    return false;
  }
  if ((trigger == Trigger::Key) != (has_key)) return false;

  out.mods = mods;
  out.trigger = trigger;
  out.key_vk = key_vk;
  normalize(out);  // 裸键（无修饰键）在这一步退成「未设置」
  return true;
}

// 绑定 → 配置串（ASCII、规范化：修饰键固定按 ctrl→alt→shift→win 排列，便于肉眼比对
// 两行差异）。未设置返回空串（落盘时就是一个空值，与「缺键」可区分）。
//
// 键盘触发**不写** "key" 这个词（"ctrl+shift+k" 而不是 "ctrl+shift+key+k"）：配置文件是
// 用户会直接打开看的东西，多一个没有信息量的词只会让人怀疑「key 是不是还有别的含义」。
inline std::string binding_to_key(const Binding& raw) {
  Binding c = raw;
  normalize(c);
  if (c.trigger == Trigger::None) return std::string();
  std::string out;
  const auto append = [&out](const std::string& word) {
    if (!out.empty()) out += "+";
    out += word;
  };
  if (c.mods & kModCtrl) append("ctrl");
  if (c.mods & kModAlt) append("alt");
  if (c.mods & kModShift) append("shift");
  if (c.mods & kModWin) append("win");
  if (c.trigger == Trigger::Key) {
    const std::string key_word = word_from_vk(c.key_vk);
    if (key_word.empty()) return std::string();  // 不可还原的主键：不写出垃圾配置
    append(key_word);
    return out;
  }
  append(trigger_word(c.trigger));
  return out;
}

// 绑定 → 界面文案（中文）。与 binding_to_key 刻意分开：配置文件要稳定可读，界面要好看，
// 两者混用会让「照着界面文案去改配置」这条路直接失效。
inline std::string binding_label(const Binding& raw) {
  Binding c = raw;
  normalize(c);
  if (c.trigger == Trigger::None) return "未设置";
  std::string out;
  const auto append = [&out](const std::string& text) {
    if (!out.empty()) out += " + ";
    out += text;
  };
  if (c.mods & kModCtrl) append("Ctrl");
  if (c.mods & kModAlt) append("Alt");
  if (c.mods & kModShift) append("Shift");
  if (c.mods & kModWin) append("Win");
  switch (c.trigger) {
    case Trigger::WheelUp:
      append("滚轮上");
      break;
    case Trigger::WheelDown:
      append("滚轮下");
      break;
    case Trigger::Key: {
      const std::string key_word = word_from_vk(c.key_vk);
      append(key_word.empty() ? std::string("?") : key_word);
      break;
    }
    case Trigger::None:
    default:
      return "未设置";
  }
  return out;
}

// 触发器 → 界面文案（分段控件每格）。
inline const char* trigger_label(Trigger t) {
  switch (t) {
    case Trigger::WheelUp:
      return "滚轮上";
    case Trigger::WheelDown:
      return "滚轮下";
    case Trigger::Key:
      return "键盘";
    case Trigger::None:
    default:
      return "未设置";
  }
}

// 触发器 → 分段控件下标（0/1/2）。未设置退 0（界面据此高亮第一格，用户仍可继续录制）。
inline int trigger_index(Trigger t) {
  switch (t) {
    case Trigger::WheelDown:
      return 1;
    case Trigger::Key:
      return 2;
    case Trigger::WheelUp:
    case Trigger::None:
    default:
      return 0;
  }
}

// 分段控件下标 → 触发器。越界退 WheelUp（界面只提供这三格，退回第一格而不是 None：
// None 不是合法选择，用户必须显式点「清除」才会变成未设置）。
inline Trigger trigger_at(int index) {
  switch (index) {
    case 1:
      return Trigger::WheelDown;
    case 2:
      return Trigger::Key;
    case 0:
    default:
      return Trigger::WheelUp;
  }
}

// 修饰键位掩码 → 界面文案（"Ctrl+Shift" / "Alt"）。录制的实时提示用：
// 用户按住 Alt 时界面要**立刻**告诉他「已按住 Alt，松开即完成」，否则他不知道自己按没按上。
inline std::string mods_label(uint8_t mods) {
  std::string out;
  const auto append = [&out](const char* text) {
    if (!out.empty()) out += "+";
    out += text;
  };
  if (mods & kModCtrl) append("Ctrl");
  if (mods & kModAlt) append("Alt");
  if (mods & kModShift) append("Shift");
  if (mods & kModWin) append("Win");
  return out;  // mods == 0 → 空串（调用方据此走引导文案分支）
}

// 录制态的引导文案（mods_label 为空时用这一句）。
//
// 两种触发方式的引导刻意不同，因为**要做的动作完全不同**：
//   · 键盘：直接按下组合键 —— 有 KeyDown 事件可等；
//   · 滚轮：按住修饰键后**松开** —— 没有「按下即完成」这个事件可等（见 commands.cpp）。
//写成同一句会让录滚轮的用户一直按住 Alt 不松手，然后以为程序卡住了。
inline const char* recording_hint(Trigger t) {
  return t == Trigger::Key ? "按下组合键即完成（Esc 取消）"
                           : "按住 Ctrl / Alt / Shift / Win 后松开（Esc 取消）";
}

// 动作 → 界面文案。
inline const char* action_label(Action a) {
  switch (a) {
    case Action::VolumeUp:
      return "音量上调";
    case Action::VolumeDown:
      return "音量下调";
    case Action::BrightnessUp:
      return "亮度上调";
    case Action::BrightnessDown:
      return "亮度下调";
    // 截图四动作的文案刻意短（≤4 字）：热键行左侧只留 96px 给标签，
    // 「快速截图（直接存盘）」这种长文案会压到右边的绑定文案上（离屏验收时可见）。
    case Action::Screenshot:
      return "截图";
    case Action::QuickCapture:
      return "快速截图";
    case Action::PinClipboard:
      return "贴图";
    case Action::TogglePins:
      return "显隐贴图";
    default:
      return "?";
  }
}

// 动作 → config.toml 的键名。四个动作各占一个顶层键（而不是塞成一张表）：
// 与本工程其余设置项（soundLockSpeed / wakeKeepAwakeMin 等）同一风格，
// 用户直接打开配置文件就能看到四个平铺的键。
inline const char* action_config_key(Action a) {
  switch (a) {
    case Action::VolumeUp:
      return "hotkeyVolumeUp";
    case Action::VolumeDown:
      return "hotkeyVolumeDown";
    case Action::BrightnessUp:
      return "hotkeyBrightnessUp";
    case Action::BrightnessDown:
      return "hotkeyBrightnessDown";
    case Action::Screenshot:
      return "hotkeyScreenshot";
    case Action::QuickCapture:
      return "hotkeyQuickCapture";
    case Action::PinClipboard:
      return "hotkeyPinClipboard";
    case Action::TogglePins:
      return "hotkeyTogglePins";
    default:
      return "hotkeyUnknown";
  }
}

// ───────────────────────── 默认配置 ─────────────────────────

// 出厂开关状态：关闭。这是本功能的默认值 —— 全局钩子在系统层面是可见的行为
// （安全软件可能拦截、个别用户不希望任何程序监听输入），升级不该替用户做这个决定。
// 也因此「关闭时钩子根本没被装上」，开销是真的0，而不是「装了但回调里立刻 return」。
inline constexpr bool kDefaultEnabled = false;

// 出厂绑定：音量上/下 = Alt + 滚轮上/下（用户指定的主形态），亮度上/下 = 未设置。
// 亮度默认不绑是有意的 —— 四个动作全默认绑上会让升级后「Alt+滚轮」在用户不知情时
// 就改变系统亮度。用户开了开关之后，也只会有他主动录制过的动作生效。
inline void default_bindings(Binding (&out)[kActionCount]) {
  for (int i = 0; i < kActionCount; ++i) out[i] = Binding{};
  out[static_cast<int>(Action::VolumeUp)] = Binding{kModAlt, Trigger::WheelUp, 0};
  out[static_cast<int>(Action::VolumeDown)] = Binding{kModAlt, Trigger::WheelDown, 0};
  // 截图四个动作的出厂绑定：**必须带修饰键**。normalize() 会把裸键（无修饰键）
  // 一律退成「未设置」—— 裸键绑定的运行期语义是「吞掉系统里该键的每一次按下」，
  // PrintScreen 正是最不能吞的那种键。
  //
  // 3.35.5：截图默认从 Ctrl+Alt+A 改成 **Alt+1**。Ctrl+Alt+A 与微信 / QQ 的截图键
  // 完全重合，装完就被对方抢走（RegisterHotKey 先到先得），用户看到的是「截图键没反应」。
  // 其余三个暂不动 —— 改默认只对「配置里没有该键」的人生效，已存过绑定的要在设置页自己改。
  out[static_cast<int>(Action::Screenshot)] = Binding{kModAlt, Trigger::Key, '1'};
  out[static_cast<int>(Action::QuickCapture)] = Binding{kModCtrl | kModAlt, Trigger::Key, 'S'};
  out[static_cast<int>(Action::PinClipboard)] = Binding{kModCtrl | kModAlt, Trigger::Key, 'V'};
  out[static_cast<int>(Action::TogglePins)] = Binding{kModCtrl | kModAlt, Trigger::Key, 'X'};
}

// ───────────────────────── 命中判定 ─────────────────────────

// 从 WM_MOUSEWHEEL 的 mouseData 位模式提取滚轮增量（典型 ±120）。
//
// mouseData 的高 16 位是增量、低 16 位是按键状态位（LBUTTON 按下等）。增量是**有符号**的，
// 必须手工符号扩展：
//
//   hi = (mouse_data >> 16) & 0xFFFF
//   结果 = (hi & 0x8000) ? hi - 0x10000 : hi
//
// 为什么不能图省事写 `static_cast<int>(GET_WHEEL_DELTA_WPARAM(mouseData))`：
// GET_WHEEL_DELTA_WPARAM 的定义是 `((WORD)(((DWORD)(wParam) >> 16) & 0xFFFF))` ——
// 返回**无符号 WORD**，外面套 `static_cast<int>` 是零扩展而不是符号扩展。于是滚轮下的
// -120（0xFF88）会变成 65416（正数），被matches_wheel 判成滚轮上，
// 表现为「Alt + 滚轮下反而把音量调高」。这类错误在界面上完全看不出来（绑定显示是对的、
// 按键也响），只有单测能拦得住。
//
// 抽成纯函数（而不是就地一行 static_cast<short>）正是为了让它能被单测覆盖：位提取那一步
// 依赖 windows.h 的 HIWORD 宏、测不了，而「符号扩展对不对」是纯算术、必须能测。
// 两个职责分开后，同类缺陷以后再也漏不出去。
inline int signed_wheel_delta(uint32_t mouse_data) {
  const uint32_t hi = (mouse_data >> 16) & 0xFFFFu;
  // 手工符号扩展而不是 static_cast<int16_t>：把「哪一步在做什么」摆在明面上，
  // 读代码的人不必去查 int16_t 的转换是否按补码实现（标准只保证补码，但显式更耐读）。
  return (hi & 0x8000u) ? static_cast<int>(hi) - 0x10000 : static_cast<int>(hi);
}

// 滚轮事件是否命中这条绑定。wheel_sign：> 0 = 滚轮上，< 0 = 滚轮下，0 = 不判定
// （0 只可能来自异常事件，按不命中处理）。
//
// mods 必须是「当前按住」的集合。Windows 在按下 Alt 之后才把 Alt 计入状态，因此按住
// Alt 滚轮时 mods 里一定有 kModAlt；而「只有 Alt、没按其它修饰键」时 mods 恰为 kModAlt，
// 两者按位相等即命中。反过来「绑了 Alt 却在按住 Alt+Ctrl 时滚轮」必须**不**命中 ——
// 否则 Ctrl+Alt+滚轮会同时触发音量与用户以为无关的动作。
inline bool matches_wheel(const Binding& raw, uint8_t mods, int wheel_sign) {
  Binding c = raw;
  normalize(c);
  if (wheel_sign == 0) return false;
  const Trigger want = (wheel_sign > 0) ? Trigger::WheelUp : Trigger::WheelDown;
  if (c.trigger != want) return false;
  return static_cast<uint8_t>(mods & kModMask) == c.mods;
}

// 按键事件是否命中这条绑定。vk 是低级键盘钩子的 wParam（虚拟键码）。
inline bool matches_key(const Binding& raw, uint8_t mods, int vk) {
  Binding c = raw;
  normalize(c);
  if (c.trigger != Trigger::Key || c.key_vk != vk) return false;
  return static_cast<uint8_t>(mods & kModMask) == c.mods;
}

// 是否值得为这次按键写诊断日志：只认「某个已配置键盘绑定的主键」，**不看当前修饰键状态**。
// 修饰键采样错 / 被 UIPI 屏蔽正是「某个程序前台时热键不生效」要排查的现场，所以不能用
// matches_key 的精确匹配来当闸门；但普通带修饰键的按键（Ctrl+C、Ctrl+V…）不该每次写盘 ——
// 热键诊断日志每条都会落一次文件（见 gui/debug_log.h），按「带修饰键就记」会把磁盘写放大。
inline bool key_is_diagnostic_candidate(const Binding (&bindings)[kActionCount], int vk) {
  for (int i = 0; i < kActionCount; ++i) {
    Binding c = bindings[i];
    normalize(c);
    if (c.trigger == Trigger::Key && c.key_vk == vk) return true;
  }
  return false;
}

// ───────────────────────── 冲突检测 ─────────────────────────

inline constexpr int kNoConflict = -1;
// 与软件内置快捷键（Ctrl+1..6 切页、Ctrl+N 新建计划）重复。它没有对应的「动作下标」，
// 因此与「与某个动作冲突」用不同的返回值区分，调用方能说清到底撞了谁。
inline constexpr int kReservedConflict = -2;

// 软件内置快捷键：Ctrl + 1..6（切页）与 Ctrl + N（新建计划）。
// 与 commands.cpp 的 dispatch_shortcut 逐字对应 —— 那里加新快捷键时这里必须同步，
// 否则用户会绑一个「在自己软件里能用、录进来却判不出冲突」的组合。
inline bool is_reserved_chord(const Binding& raw) {
  Binding c = raw;
  normalize(c);
  if (c.trigger != Trigger::Key) return false;
  if (static_cast<uint8_t>(c.mods & kModMask) != kModCtrl) return false;
  if (c.key_vk >= '1' && c.key_vk <= '6') return true;
  return c.key_vk == 'N';
}

// 冲突判定。self_index 是「正在被编辑」的动作下标（它自己的旧绑定不算冲突）。
// 未设置的候选永远不冲突。
// 返回：kNoConflict / kReservedConflict / 另一个动作的下标。
inline int find_conflict(const Binding (&bindings)[kActionCount], const Binding& candidate,
                         int self_index) {
  Binding c = candidate;
  normalize(c);
  if (c.trigger == Trigger::None) return kNoConflict;
  for (int i = 0; i < kActionCount; ++i) {
    if (i == self_index) continue;
    if (bindings[i] == c) return i;
  }
  if (is_reserved_chord(c)) return kReservedConflict;
  return kNoConflict;
}

// 冲突返回值 → 提示文案（一次性 Toast）。纯逻辑：措辞统一在这里，页面与命令处理不各写一份。
inline std::string conflict_message(int conflict) {
  if (conflict == kNoConflict) return std::string();
  if (conflict == kReservedConflict) return "与软件内置快捷键（Ctrl+1..6 / Ctrl+N）重复";
  if (conflict >= 0 && conflict < kActionCount) {
    return std::string("与「") + action_label(static_cast<Action>(conflict)) + "」重复";
  }
  return "与其它绑定重复";
}

}  // namespace hotkey_math
