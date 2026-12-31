// 键盘热力图纯逻辑（3.43.0）。**不 include <windows.h>、不碰任何句柄**，可被测试目标
// 独立链接（与 display_math.h / wake_repeat.h 同一约定）。
//
// 这里收口四类易错逻辑，任何一条错了都只能靠「盯着看截图」才发现，因此必须有单测：
//   1) 色阶档位映射：count → 档位 0..4（移植 Tools3000 的 computeKeyHeatStyle，s = pow(intensity, 0.45)
//      的非线性感知 + 四档阈值）。写成线性或用错阈值会让「中频键」和「巅峰键」颜色挤在一起。
//   2) 按键 → KeyDef 合并统计：一个键帽可绑定多个 vkCode（左右 Shift / Ctrl / Alt 把「专用码」与
//      「通用码」合并），合并时逐桶相加。漏掉合并会让左 Shift 明明按了很多却始终是冷色。
//   3) 最高频键：遍历全键盘所有键位取最大合并计数（并列取先出现的，与移植源的严格大于语义一致）。
//     只统计「当前布局里有的键」而不是原始 vk 桶，否则会出现「最高频键名字是空的」。
//   4) 跨天清零判定：记录数据所属的本地日期（YYYYMMDD），与当前日期不同即应清零；首次（0）不清。
//      小时槽下标（hour_slot）也在这里：分小时计数的越界值必须夹到 0..23，否则会写坏数组。
//   5) 布局档位裁剪：104 / 87（TKL）/ 68% / 60 四档决定画不画 F 行、编辑方向键簇、小键盘簇，
//      以及可用键宽单位。写死「22 个单位」会让 87/68/60 布局在右侧留下大片空白；档位与标题
//      文案不同源则会出现「标题写着 87 键 TKL、画面还是 104」。
//      落盘下标（0/1/2/3）与段控显示顺序（104 → 87 → 68% → 60）**不同序**，两套换算都收在
//      第 5 节：落盘下标不可重排（旧 config.toml 的 "104"/"87"/"60" 必须原样有效），段控按
//      键盘大小递减排列。
//   6) 键帽悬浮卡片落位：默认在键帽下方，下方放不下才翻上去，顶部行必须保持向下（否则卡片
//      越过键盘卡片顶边压住上方的图表区）。这类越界只有鼠标停在特定键上才看得出，必须单测。
//
// 键位布局数据直接移植自 Tools3000/ui/src/components/KeyboardHeatmap.tsx 的
// MAIN_F_ROW / MAIN_ALPHA_ROWS / NAV_SYS_ROW / NAV_EDIT_ROWS / NAV_ARROW_ROWS / NUMPAD_GRID_KEYS
// （含 vkCode 与 flex 宽度）。数据放在本头而非页面，是为了让「最高频键」遍历与页面绘制
// **共用同一份布局** —— 两处各抄一份迟早会漂（出现「页面上画了某个键、统计却不认它」）。
#pragma once

#include <array>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <string>

namespace keyboard_heat {

// 一个 VK 桶的数量上限（Win32 虚拟键码是 1 字节，LL 钩子的 vkCode 也落在这个范围）。
constexpr int kVkCount = 256;

// 一个键帽定义。vk 最多两枚：主码 + 可选「通用码 / 扩展码」，合并统计时逐桶相加。
// vk[1] == -1 表示只有一枚（也允许 >255 的扩展码，例如小键盘回车的 0x10D —— 它不会命中
// 任何真实 VK 桶，合并计数恒为 0，与移植源行为一致，属于键盘按 VK 计数的固有局限）。
struct KeyDef {
  const char* label;      // 键帽上显示的短标签（"Esc" / "A" / "↑" ...）
  const char* full_name;  // 完整名（用于最高频键徽章与悬浮提示）；nullptr = 用 label
  int vk[2];
  float flex;  // 相对宽度（1.0 = 一个标准单位）
};

// F 功能键行含不等宽占位（gap），因此单独一种行元素。
struct FRowItem {
  bool gap;    // true = 占位，不画键帽、不参与计数
  float flex;  // 占位或键帽的相对宽度
  KeyDef key;  // gap 时忽略
};

// 方向键区含空位。
struct ArrowItem {
  bool empty;
  KeyDef key;
};

// 小键盘网格键：row/col 从 1 起，*_span 默认 1（“+”纵向跨两行、“0”横向跨两列、“Enter”纵向跨两行）。
struct NumpadKey {
  KeyDef key;
  int row;
  int col;
  int row_span;
  int col_span;
};

// ── 1. 主键区 F 行（Esc + F1..F12，含三段不等宽间隙）──
inline constexpr FRowItem kMainFRow[] = {
    {false, 1.0f, {"Esc", "Escape", {0x1B, -1}, 1.0f}},
    {true, 0.75f, {}},
    {false, 1.0f, {"F1", nullptr, {0x70, -1}, 1.0f}},
    {false, 1.0f, {"F2", nullptr, {0x71, -1}, 1.0f}},
    {false, 1.0f, {"F3", nullptr, {0x72, -1}, 1.0f}},
    {false, 1.0f, {"F4", nullptr, {0x73, -1}, 1.0f}},
    {true, 0.5f, {}},
    {false, 1.0f, {"F5", nullptr, {0x74, -1}, 1.0f}},
    {false, 1.0f, {"F6", nullptr, {0x75, -1}, 1.0f}},
    {false, 1.0f, {"F7", nullptr, {0x76, -1}, 1.0f}},
    {false, 1.0f, {"F8", nullptr, {0x77, -1}, 1.0f}},
    {true, 0.5f, {}},
    {false, 1.0f, {"F9", nullptr, {0x78, -1}, 1.0f}},
    {false, 1.0f, {"F10", nullptr, {0x79, -1}, 1.0f}},
    {false, 1.0f, {"F11", nullptr, {0x7A, -1}, 1.0f}},
    {false, 1.0f, {"F12", nullptr, {0x7B, -1}, 1.0f}},
};

// ── 2. 主键区字母/数字五行 ──
inline constexpr KeyDef kNumRow[] = {
    {"`", "Backquote / Tilde", {0xC0, -1}, 1.0f},
    {"1", nullptr, {0x31, -1}, 1.0f}, {"2", nullptr, {0x32, -1}, 1.0f},
    {"3", nullptr, {0x33, -1}, 1.0f}, {"4", nullptr, {0x34, -1}, 1.0f},
    {"5", nullptr, {0x35, -1}, 1.0f}, {"6", nullptr, {0x36, -1}, 1.0f},
    {"7", nullptr, {0x37, -1}, 1.0f}, {"8", nullptr, {0x38, -1}, 1.0f},
    {"9", nullptr, {0x39, -1}, 1.0f}, {"0", nullptr, {0x30, -1}, 1.0f},
    {"-", "Minus", {0xBD, -1}, 1.0f}, {"=", "Equals", {0xBB, -1}, 1.0f},
    {"Bksp", "Backspace", {0x08, -1}, 2.0f},
};
inline constexpr KeyDef kQwertyRow[] = {
    {"Tab", "Tab", {0x09, -1}, 1.5f},
    {"Q", nullptr, {0x51, -1}, 1.0f}, {"W", nullptr, {0x57, -1}, 1.0f},
    {"E", nullptr, {0x45, -1}, 1.0f}, {"R", nullptr, {0x52, -1}, 1.0f},
    {"T", nullptr, {0x54, -1}, 1.0f}, {"Y", nullptr, {0x59, -1}, 1.0f},
    {"U", nullptr, {0x55, -1}, 1.0f}, {"I", nullptr, {0x49, -1}, 1.0f},
    {"O", nullptr, {0x4F, -1}, 1.0f}, {"P", nullptr, {0x50, -1}, 1.0f},
    {"[", "Left Bracket", {0xDB, -1}, 1.0f}, {"]", "Right Bracket", {0xDD, -1}, 1.0f},
    {"\\", "Backslash", {0xDC, -1}, 1.5f},
};
inline constexpr KeyDef kAsdfRow[] = {
    {"Caps", "Caps Lock", {0x14, -1}, 1.75f},
    {"A", nullptr, {0x41, -1}, 1.0f}, {"S", nullptr, {0x53, -1}, 1.0f},
    {"D", nullptr, {0x44, -1}, 1.0f}, {"F", nullptr, {0x46, -1}, 1.0f},
    {"G", nullptr, {0x47, -1}, 1.0f}, {"H", nullptr, {0x48, -1}, 1.0f},
    {"J", nullptr, {0x4A, -1}, 1.0f}, {"K", nullptr, {0x4B, -1}, 1.0f},
    {"L", nullptr, {0x4C, -1}, 1.0f}, {";", "Semicolon", {0xBA, -1}, 1.0f},
    {"'", "Quote", {0xDE, -1}, 1.0f}, {"Enter", "Enter", {0x0D, -1}, 2.25f},
};
inline constexpr KeyDef kZxcvRow[] = {
    // 左 Shift 合并「专用 0xA0」与「通用 0x10」两枚码。
    {"Shift", "Left Shift", {0xA0, 0x10}, 2.25f},
    {"Z", nullptr, {0x5A, -1}, 1.0f}, {"X", nullptr, {0x58, -1}, 1.0f},
    {"C", nullptr, {0x43, -1}, 1.0f}, {"V", nullptr, {0x56, -1}, 1.0f},
    {"B", nullptr, {0x42, -1}, 1.0f}, {"N", nullptr, {0x4E, -1}, 1.0f},
    {"M", nullptr, {0x4D, -1}, 1.0f}, {",", "Comma", {0xBC, -1}, 1.0f},
    {".", "Period", {0xBE, -1}, 1.0f}, {"/", "Slash", {0xBF, -1}, 1.0f},
    {"Shift", "Right Shift", {0xA1, -1}, 2.75f},
};
inline constexpr KeyDef kBottomRow[] = {
    {"Ctrl", "Left Control", {0xA2, 0x11}, 1.25f},
    {"Win", "Windows Key", {0x5B, -1}, 1.25f},
    {"Alt", "Left Alt", {0xA4, 0x12}, 1.25f},
    {"Space", "Spacebar", {0x20, -1}, 6.25f},
    {"Alt", "Right Alt", {0xA5, -1}, 1.25f},
    {"Win", "Right Windows", {0x5C, -1}, 1.25f},
    {"Menu", "Context Menu", {0x5D, -1}, 1.25f},
    {"Ctrl", "Right Control", {0xA3, -1}, 1.25f},
};

// ── 2b. 68% 配列（3.43.x，SKYLOONG GK68HE 一类 68 配列）──
//
// 与上面 104 的行数据**不共用**：同一枚键在两个配列里宽度不同（backspace 2u / 右 Shift 1.75u /
// 回车 2.25u / 空格 6.25u），右列与方向键的位置也不一样，硬套 104 的行只会画出「104 少两簇」。
// 每行 flex 总和必须对齐（不齐行尾就会参差，只有盯着截图才看得出来）：第 1 行 15u（esc 起、
// backspace 2u 收尾），第 2~5 行 16u = 主键区 15u + 行尾 1u 右列（del / pg up / pg dn，底行与
// 第 4 行行尾是方向键）。第 1 行行尾那 1u 是两颗**旋钮**：不是按键、没有 VK、不参与计数，
// 页面只画成无计数装饰，所以这里不给它留 flex。
//
// 三处刻意的取舍（照用户的 68 配列图定的，别按 65% 的老印象改回去）：
//   · 无 F 行：F1..F12 在 Fn 层（F1 = Fn+1，依次类推），主视图最上面一行就是数字行，
//     也不为 Fn 层另开绘制。
//   · esc 键帽坐的是 `~ 的物理键位：默认层发 Esc（0x1B）、Fn 层才是 `~（0xC0），因此这枚键帽
//     合并**两枚 VK**（0x1B + 0xC0）。只挂 0xC0 会让用户天天按的 Esc 在这页上永远是冷色；
//     只挂 0x1B 则丢掉 Fn 层 `~ 的计数。
//   · Fn 键在硬件层就被吃掉，到不了 Windows，没有 VK 可挂 —— vk 写 -1，恒为 0 次，只画键帽。
//
// 这些行只用于**绘制**：top_key 仍扫 104 的规范行（68 的每一枚 VK 在上面都已有归属，
// 再扫一遍只会让「最高频键」在两套键帽名之间随缘挑一个）。
inline constexpr KeyDef k68Row1[] = {
    {"Esc", "Escape", {0x1B, 0xC0}, 1.0f},
    {"1", nullptr, {0x31, -1}, 1.0f}, {"2", nullptr, {0x32, -1}, 1.0f},
    {"3", nullptr, {0x33, -1}, 1.0f}, {"4", nullptr, {0x34, -1}, 1.0f},
    {"5", nullptr, {0x35, -1}, 1.0f}, {"6", nullptr, {0x36, -1}, 1.0f},
    {"7", nullptr, {0x37, -1}, 1.0f}, {"8", nullptr, {0x38, -1}, 1.0f},
    {"9", nullptr, {0x39, -1}, 1.0f}, {"0", nullptr, {0x30, -1}, 1.0f},
    {"-", "Minus", {0xBD, -1}, 1.0f}, {"=", "Equals", {0xBB, -1}, 1.0f},
    {"Bksp", "Backspace", {0x08, -1}, 2.0f},
};
inline constexpr KeyDef k68Row2[] = {
    {"Tab", "Tab", {0x09, -1}, 1.5f},
    {"Q", nullptr, {0x51, -1}, 1.0f}, {"W", nullptr, {0x57, -1}, 1.0f},
    {"E", nullptr, {0x45, -1}, 1.0f}, {"R", nullptr, {0x52, -1}, 1.0f},
    {"T", nullptr, {0x54, -1}, 1.0f}, {"Y", nullptr, {0x59, -1}, 1.0f},
    {"U", nullptr, {0x55, -1}, 1.0f}, {"I", nullptr, {0x49, -1}, 1.0f},
    {"O", nullptr, {0x4F, -1}, 1.0f}, {"P", nullptr, {0x50, -1}, 1.0f},
    {"[", "Left Bracket", {0xDB, -1}, 1.0f}, {"]", "Right Bracket", {0xDD, -1}, 1.0f},
    {"\\", "Backslash", {0xDC, -1}, 1.5f},
    // 行尾 1u 右列（第 2 行）：del。
    {"Del", "Delete", {0x2E, -1}, 1.0f},
};
inline constexpr KeyDef k68Row3[] = {
    {"Caps", "Caps Lock", {0x14, -1}, 1.75f},
    {"A", nullptr, {0x41, -1}, 1.0f}, {"S", nullptr, {0x53, -1}, 1.0f},
    {"D", nullptr, {0x44, -1}, 1.0f}, {"F", nullptr, {0x46, -1}, 1.0f},
    {"G", nullptr, {0x47, -1}, 1.0f}, {"H", nullptr, {0x48, -1}, 1.0f},
    {"J", nullptr, {0x4A, -1}, 1.0f}, {"K", nullptr, {0x4B, -1}, 1.0f},
    {"L", nullptr, {0x4C, -1}, 1.0f}, {";", "Semicolon", {0xBA, -1}, 1.0f},
    {"'", "Quote", {0xDE, -1}, 1.0f}, {"Enter", "Enter", {0x0D, -1}, 2.25f},
    // 行尾 1u 右列（第 3 行）：pg up。
    {"PgUp", "Page Up", {0x21, -1}, 1.0f},
};
inline constexpr KeyDef k68Row4[] = {
    {"Shift", "Left Shift", {0xA0, 0x10}, 2.25f},
    {"Z", nullptr, {0x5A, -1}, 1.0f}, {"X", nullptr, {0x58, -1}, 1.0f},
    {"C", nullptr, {0x43, -1}, 1.0f}, {"V", nullptr, {0x56, -1}, 1.0f},
    {"B", nullptr, {0x42, -1}, 1.0f}, {"N", nullptr, {0x4E, -1}, 1.0f},
    {"M", nullptr, {0x4D, -1}, 1.0f}, {",", "Comma", {0xBC, -1}, 1.0f},
    {".", "Period", {0xBE, -1}, 1.0f}, {"/", "Slash", {0xBF, -1}, 1.0f},
    {"Shift", "Right Shift", {0xA1, -1}, 1.75f},
    // 第 4 行行尾：↑（正压在底行 ↓ 的上方），再往右才是右列的 pg dn。
    {"↑", "Up Arrow", {0x26, -1}, 1.0f},
    {"PgDn", "Page Down", {0x22, -1}, 1.0f},
};
inline constexpr KeyDef k68Row5[] = {
    {"Ctrl", "Left Control", {0xA2, 0x11}, 1.25f},
    {"Win", "Windows Key", {0x5B, -1}, 1.25f},
    {"Alt", "Left Alt", {0xA4, 0x12}, 1.25f},
    {"Space", "Spacebar", {0x20, -1}, 6.25f},
    {"Alt", "Right Alt", {0xA5, -1}, 1.0f},
    // Fn 没有 VK（硬件层就吃掉了），只画键帽、恒 0 次。
    {"Fn", "Function", {-1, -1}, 1.0f},
    {"Ctrl", "Right Control", {0xA3, -1}, 1.0f},
    // 底行行尾方向键（← ↓ →），占了右列那一格，所以底行也是 16u。
    {"←", "Left Arrow", {0x25, -1}, 1.0f},
    {"↓", "Down Arrow", {0x28, -1}, 1.0f},
    {"→", "Right Arrow", {0x27, -1}, 1.0f},
};

// ── 3. 编辑与方向键区 ──
inline constexpr KeyDef kNavSysRow[] = {
    {"Prt", "Print Screen", {0x2C, -1}, 1.0f},
    {"Scr", "Scroll Lock", {0x91, -1}, 1.0f},
    {"Pau", "Pause Break", {0x13, -1}, 1.0f},
};
inline constexpr KeyDef kNavEditRow1[] = {
    {"Ins", "Insert", {0x2D, -1}, 1.0f},
    {"Home", "Home", {0x24, -1}, 1.0f},
    {"PgUp", "Page Up", {0x21, -1}, 1.0f},
};
inline constexpr KeyDef kNavEditRow2[] = {
    {"Del", "Delete", {0x2E, -1}, 1.0f},
    {"End", "End", {0x23, -1}, 1.0f},
    {"PgDn", "Page Down", {0x22, -1}, 1.0f},
};
inline constexpr ArrowItem kArrowRow1[] = {
    {true, {}},
    {false, {"↑", "Up Arrow", {0x26, -1}, 1.0f}},
    {true, {}},
};
inline constexpr ArrowItem kArrowRow2[] = {
    {false, {"←", "Left Arrow", {0x25, -1}, 1.0f}},
    {false, {"↓", "Down Arrow", {0x28, -1}, 1.0f}},
    {false, {"→", "Right Arrow", {0x27, -1}, 1.0f}},
};

// ── 4. 数字小键盘区（4 列 × 5 行网格）──
inline constexpr NumpadKey kNumpadGridKeys[] = {
    {{"Num", "Num Lock", {0x90, -1}, 1.0f}, 1, 1, 1, 1},
    {{"/", "Numpad /", {0x6F, -1}, 1.0f}, 1, 2, 1, 1},
    {{"*", "Numpad *", {0x6A, -1}, 1.0f}, 1, 3, 1, 1},
    {{"-", "Numpad -", {0x6D, -1}, 1.0f}, 1, 4, 1, 1},
    {{"7", "Numpad 7", {0x67, -1}, 1.0f}, 2, 1, 1, 1},
    {{"8", "Numpad 8", {0x68, -1}, 1.0f}, 2, 2, 1, 1},
    {{"9", "Numpad 9", {0x69, -1}, 1.0f}, 2, 3, 1, 1},
    {{"+", "Numpad +", {0x6B, -1}, 1.0f}, 2, 4, 2, 1},
    {{"4", "Numpad 4", {0x64, -1}, 1.0f}, 3, 1, 1, 1},
    {{"5", "Numpad 5", {0x65, -1}, 1.0f}, 3, 2, 1, 1},
    {{"6", "Numpad 6", {0x66, -1}, 1.0f}, 3, 3, 1, 1},
    {{"1", "Numpad 1", {0x61, -1}, 1.0f}, 4, 1, 1, 1},
    {{"2", "Numpad 2", {0x62, -1}, 1.0f}, 4, 2, 1, 1},
    {{"3", "Numpad 3", {0x63, -1}, 1.0f}, 4, 3, 1, 1},
    {{"Enter", "Numpad Enter", {0x10D, -1}, 1.0f}, 4, 4, 2, 1},
    {{"0", "Numpad 0", {0x60, -1}, 1.0f}, 5, 1, 1, 2},
    {{".", "Numpad .", {0x6E, -1}, 1.0f}, 5, 3, 1, 1},
};

// 取键帽的展示全名（full_name 为空则退 label，绝不返回 nullptr）。
inline const char* display_name(const KeyDef& k) { return k.full_name ? k.full_name : k.label; }

// 单个键帽的合并计数：把它的每一枚 vk 对应的桶相加（越界码忽略）。
inline std::uint32_t key_count(const KeyDef& k, const std::uint32_t counts[kVkCount]) {
  std::uint32_t sum = 0;
  for (int i = 0; i < 2; ++i) {
    const int vk = k.vk[i];
    if (vk >= 0 && vk < kVkCount) sum += counts[vk];
  }
  return sum;
}

// 全键盘当日总击键数（所有 VK 桶之和）。
inline std::uint64_t total_keystrokes(const std::uint32_t counts[kVkCount]) {
  std::uint64_t sum = 0;
  for (int i = 0; i < kVkCount; ++i) sum += counts[i];
  return sum;
}

// 热力档位：0 = 空闲，1..4 = 由冷到巅峰。intensity = count / maxCount ∈ [0,1]。
// s = pow(intensity, 0.45) 夹到 [0,1]（移植源的非线性感知）；阈值 0.28 / 0.60 / 0.88。
inline int heat_level(std::uint32_t count, float intensity) {
  if (count <= 0) return 0;
  float s = std::pow(intensity, 0.45f);
  if (s < 0.0f) s = 0.0f;
  if (s > 1.0f) s = 1.0f;
  if (s < 0.28f) return 1;
  if (s < 0.60f) return 2;
  if (s < 0.88f) return 3;
  return 4;
}

// 档位对应的配色（0xRRGGBB，由页面转成 gui::Color）。移植源是 CSS 渐变，本工程自绘用
// 单色实心近似：高两档取「粉橙 / 橙红」的偏暖色、配白字；低两档取紫系配浅字。
// level 之外的配色对单测无意义，但集中在这里可保证「改一次主题只改一处」。
struct KeyHeatStyle {
  int level = 0;
  std::uint32_t bg = 0x24272F;
  std::uint32_t border = 0x34373F;
  std::uint32_t text = 0xB8BDC9;
  std::uint32_t accent = 0x000000;  // 次级点/角标色；0 表示不画
};

inline KeyHeatStyle compute_key_heat_style(std::uint32_t count, float intensity) {
  KeyHeatStyle st;
  st.level = heat_level(count, intensity);
  switch (st.level) {
    case 0:
      st.bg = 0x24272F;
      st.border = 0x34373F;
      st.text = 0xB8BDC9;
      st.accent = 0x000000;
      break;
    case 1:
      st.bg = 0x3A2B5C;
      st.border = 0x8B5CF6;
      st.text = 0xEBDDFF;
      st.accent = 0xB794F6;
      break;
    case 2:
      st.bg = 0x6D28D9;
      st.border = 0xC4B5FD;
      st.text = 0xFFFFFF;
      st.accent = 0xDDD1FE;
      break;
    case 3:
      st.bg = 0xE0457B;
      st.border = 0xFDBAA4;
      st.text = 0xFFFFFF;
      st.accent = 0xFFE0C2;
      break;
    default:
      st.bg = 0xF97316;
      st.border = 0xFEF08A;
      st.text = 0xFFFFFF;
      st.accent = 0xFFF3C4;
      break;
  }
  return st;
}

// 最高频键结果。found=false 表示全天 0 击键（页面据此显示「暂无数据」徽章）。
struct TopKey {
  const char* label = "";
  const char* full_name = "";
  std::uint32_t count = 0;
  bool found = false;
};

// 遍历全键盘所有键位，取合并计数最大的那个（并列取先出现的，与移植源的严格大于一致）。
inline TopKey top_key(const std::uint32_t counts[kVkCount]) {
  TopKey best;
  auto inspect = [&](const KeyDef& k) {
    const std::uint32_t c = key_count(k, counts);
    if (c > best.count) {
      best.count = c;
      best.label = k.label;
      best.full_name = display_name(k);
      best.found = true;
    }
  };
  for (const auto& item : kMainFRow) {
    if (!item.gap) inspect(item.key);
  }
  for (const auto& k : kNumRow) inspect(k);
  for (const auto& k : kQwertyRow) inspect(k);
  for (const auto& k : kAsdfRow) inspect(k);
  for (const auto& k : kZxcvRow) inspect(k);
  for (const auto& k : kBottomRow) inspect(k);
  for (const auto& k : kNavSysRow) inspect(k);
  for (const auto& k : kNavEditRow1) inspect(k);
  for (const auto& k : kNavEditRow2) inspect(k);
  for (const auto& item : kArrowRow1) {
    if (!item.empty) inspect(item.key);
  }
  for (const auto& item : kArrowRow2) {
    if (!item.empty) inspect(item.key);
  }
  for (const auto& item : kNumpadGridKeys) inspect(item.key);
  return best;
}

// 日期编码：YYYYMMDD（本地日期）。跨天判定只比较这个整数，不涉及时区换算细节。
inline int encode_day(int year, int month, int day) { return year * 10000 + month * 100 + day; }

// 跨天清零判定：stored_day 是当前计数所属的日期，current_day 是此刻的本地日期。
// stored_day == 0 表示还没记过（首次），**不清零**（只做初始化）；两者不同则需要清零。
inline bool should_clear_for_new_day(int stored_day, int current_day) {
  return stored_day != 0 && stored_day != current_day;
}

// 一天的小时槽数（今日档折线的 24 个点，下标 = 本地小时 0..23）。
constexpr int kHourCount = 24;

// 小时槽下标：把「本地小时」夹到 0..23。GetLocalTime 的 wHour 本来就在范围内，
// 但恢复 / 解析路径上的值可能是手改坏值，越界必须落到合法槽位而不是写坏数组。
inline int hour_slot(int hour) {
  if (hour < 0) return 0;
  if (hour >= kHourCount) return kHourCount - 1;
  return hour;
}

// ───────────────────────── 5. 布局档位（104 / 87 / 68% / 60）─────────────────────────
//
// 与 Tools3000/ui/src/components/KeyboardHeatmap.tsx 的 layoutMode 同义（那里是
// `layoutMode !== '60'` 才画编辑/方向键簇、`layoutMode === '104'` 才画小键盘簇）。
// 裁剪只影响**画什么**，不影响计数与最高频键：键盘钩子收的是 VK 桶，与布局无关。
//
// 枚举值就是**落盘下标 / 命令槽位下标**：0/1/2 的含义不可重排（用户 config.toml 里已经存着
// "104"/"87"/"60"，档位选择必须原样有效），新增档一律追加在末尾 —— 68% 是 3。
// 分段选择器的**显示顺序**按键盘大小递减（104 → 87 → 68% → 60），与落盘下标不同序：
// 两套换算都收在本节（layout_index / layout_segment_index），页面与命令分发共用同一份。
enum class Layout { Full104 = 0, Tkl87 = 1, Compact60 = 2, Compact68 = 3 };

// F 行（Esc + F1..F12）：68% 配列没有 F 行（F1..F12 在 Fn 层），主键区最上面一行就是数字行。
inline bool shows_f_row(Layout l) { return l != Layout::Compact68; }
// 小键盘簇（4 单位宽）只在 104 档出现。
inline bool shows_numpad(Layout l) { return l == Layout::Full104; }
// 编辑 / 方向键整簇（3 单位宽：PrtScr 行 + Ins/Home/PgUp + Del/End/PgDn + 倒 T 方向键）
// 在 104 与 87 档出现；68% 与 60 档都没有这个簇。
inline bool shows_nav(Layout l) { return l == Layout::Full104 || l == Layout::Tkl87; }
// 68% 配列：主键区每行 15u，行尾另有 1u 右列（del / pg up / pg dn），底行与第 4 行行尾自带
// 方向键 —— 整档 16u、**只有 1 个簇**，不用 3u 倒 T 方向键簇（那是 104/87 编辑簇里的画法）。
// 页面据它切换到 k68Row1..k68Row5 五行（见 page_keyboard.cpp）。
inline bool is_compact68(Layout l) { return l == Layout::Compact68; }

// 主键区行数（含 F 行）：104/87/60 是 F 行 + 5 行字母区，68% 只有 5 行（数字行起）。
inline int main_rows(Layout l) { return shows_f_row(l) ? 6 : 5; }

// 该档一共多少「标准键宽单位」：主键区 15 + 右侧 3 单位编辑簇 + 小键盘 4；68% 是主键区 15
// 加行尾 1u 右列（= 16u，底行行尾的方向键就落在这 16u 里）。
// 页面按它分摊可用宽度：写死 22 会让 87/68/60 布局右侧留下大片空白。
inline int layout_units(Layout l) {
  return 15 + (shows_nav(l) ? 3 : 0) + (shows_numpad(l) ? 4 : 0) + (is_compact68(l) ? 1 : 0);
}

// 横向簇数（页面按它分摊簇间距）：104 = 3，87 = 2，68% 与 60 = 1
// （68% 的右列与方向键都在行内、与主键区同一条网格，不另起簇也不留簇间距）。
inline int layout_clusters(Layout l) {
  return 1 + (shows_nav(l) ? 1 : 0) + (shows_numpad(l) ? 1 : 0);
}

// 档位下标（0/1/2/3）↔ 枚举。**这是落盘与命令槽位的下标空间**，越界一律夹到 104。
inline int layout_index(Layout l) { return static_cast<int>(l); }
inline Layout layout_from_index(int index) {
  if (index == static_cast<int>(Layout::Tkl87)) return Layout::Tkl87;
  if (index == static_cast<int>(Layout::Compact60)) return Layout::Compact60;
  if (index == static_cast<int>(Layout::Compact68)) return Layout::Compact68;
  return Layout::Full104;
}

// 落盘用的键（config.toml 的 keyboardLayout）：沿用设备名，68% 写 "68"。
inline const char* layout_key(Layout l) {
  switch (l) {
    case Layout::Tkl87: return "87";
    case Layout::Compact60: return "60";
    case Layout::Compact68: return "68";
    default: return "104";
  }
}

// 读盘：认不出的值（手改坏值 / 缺键）一律退 104 —— 默认档与首次启动一致，
// 绝不因一个坏字符串让整块键盘消失。68% 同时认 "68"（与其它档同一套设备名）、"65"
// （3.43.1 曾把这一档当 65% 落盘，用户机器上的存量配置必须原样有效）与 "3"
// （与落盘下标一致，方便手改）—— 三个写法都指同一个下标 3，不是两档。
inline Layout layout_from_key(const std::string& key) {
  if (key == "87") return Layout::Tkl87;
  if (key == "60") return Layout::Compact60;
  if (key == "68" || key == "65" || key == "3") return Layout::Compact68;
  return Layout::Full104;
}

// 标题 / 分段选择器上的档名（标题文案必须与它同源，否则会出现「写着 87、画的是 104」）。
inline const char* layout_title(Layout l) {
  switch (l) {
    case Layout::Tkl87: return "87 键 TKL";
    case Layout::Compact60: return "60 键主键区";
    case Layout::Compact68: return "68% 布局";
    default: return "104 全键盘";
  }
}

// 分段选择器的显示顺序：按键盘大小递减 104 → 87 → 68% → 60（68% 插在 87 与 60 之间）。
// 页面按它取档名与槽位，因此「段控里第几格」与「落盘下标」不会各自为政。
inline constexpr Layout kLayoutSegments[] = {Layout::Full104, Layout::Tkl87, Layout::Compact68,
                                             Layout::Compact60};
inline constexpr int kLayoutSegmentCount = static_cast<int>(std::size(kLayoutSegments));

// 档位 → 段控格位（0 起）。越界 / 认不出的档退回 0（第一格 104）。
inline int layout_segment_index(Layout l) {
  for (int i = 0; i < kLayoutSegmentCount; ++i) {
    if (kLayoutSegments[i] == l) return i;
  }
  return 0;
}

// 段控格位 → 档位。越界退 104（与 layout_from_index 的兜底一致）。
inline Layout layout_from_segment_index(int index) {
  if (index < 0 || index >= kLayoutSegmentCount) return Layout::Full104;
  return kLayoutSegments[index];
}

// ───────────────────────── 6. 键帽悬浮卡片落位 ─────────────────────────
//
// 纯数学，绘制层（gui/page_keyboard.cpp）与单测共用同一份规则。
// safe_* 是允许画卡片的区域（键盘卡片内边界），tip_* 是卡片自身尺寸。
// 规则（顺序即优先级）：
//   1) 默认放在键帽**下方** gap 处，水平以键帽为中心；
//   2) 下方放不下（越过 safe_bottom）且上方放得下 → 翻到键帽上方；
//   3) 上方也放不下（顶部两行就是这种情况）→ **保持下方**（顶部行向下翻转），
//      宁可盖住下一行键帽，也不能让卡片越过键盘卡片顶边压住上方的图表区；
//   4) 水平按 safe_left / safe_right 钳制，垂直再做一次兜底钳制（卡片比可用区域还高时
//      贴顶，返回值恒落在 safe 区域内侧）。
struct TipPoint {
  float x = 0.0f;
  float y = 0.0f;
};

inline TipPoint keycap_tip_place(float key_x, float key_y, float key_w, float key_h,
                                 float tip_w, float tip_h, float safe_left, float safe_top,
                                 float safe_right, float safe_bottom, float gap = 6.0f) {
  TipPoint pt;
  pt.x = key_x + (key_w - tip_w) * 0.5f;
  const float below = key_y + key_h + gap;
  const float above = key_y - gap - tip_h;
  pt.y = below;
  if (below + tip_h > safe_bottom && above >= safe_top) pt.y = above;

  const float max_x = safe_right - tip_w;
  if (pt.x > max_x) pt.x = max_x;
  if (pt.x < safe_left) pt.x = safe_left;
  const float max_y = safe_bottom - tip_h;
  if (pt.y > max_y) pt.y = max_y;
  if (pt.y < safe_top) pt.y = safe_top;
  return pt;
}

}  // namespace keyboard_heat
