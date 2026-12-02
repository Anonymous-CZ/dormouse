// 「选择时刻」弹层（DlgKind::PickTime）的纯逻辑：格子编号 ↔ 时 / 分语义、分钟步进环绕、
// 网格几何。**刻意不 include <windows.h> / 不依赖 GDI+ 与任何 GUI 状态**（与 tooltip_math、
// scroll_math、quick_panel_math 同款），因此可由 test_time_picker_math 独立链接回归。
//
// 为什么要单独抽这一层：面板把 38 个命中格压成一段连续编号（0..23 时、24..35 分、
// 36 = −1 分、37 = +1 分），绘制与命令处理两边都要按同一套规则把编号翻译成数字。
// 各写一份的后果是「点了 07:00 却设成 07:05」这类只在特定格子上出现、肉眼极难发现的错位。
//
// 3.15.0 引入（原先是原生 DTP，见 version.h）。
#pragma once

namespace gui {
namespace time_picker_math {

// 时：00..23，一格一小时，8 列 3 行。
constexpr int kHourCells = 24;
constexpr int kHourColumns = 8;

// 分：5 分钟一档（00/05/…/55），共 12 格，6 列 2 行。
// 想选 07 分怎么办：输入框里直接敲（字段仍是普通 EDIT），或先用 −1/+1 精调按钮走到。
constexpr int kMinuteStep = 5;
constexpr int kMinuteCells = 60 / kMinuteStep;
constexpr int kMinuteColumns = 6;

// 连续编号：0..23 时 | 24..35 分 | 36 −1 分 | 37 +1 分。
constexpr int kCellCount = kHourCells + kMinuteCells;
constexpr int kMinuteDown = kCellCount;
constexpr int kMinuteUp = kCellCount + 1;
constexpr int kCmdCount = kCellCount + 2;

constexpr bool is_hour_cell(int index) { return index >= 0 && index < kHourCells; }
constexpr bool is_minute_cell(int index) {
  return index >= kHourCells && index < kCellCount;
}
constexpr bool is_valid_cmd(int index) { return index >= 0 && index < kCmdCount; }

// 格编号 → 小时（只有 is_hour_cell 成立时才有意义；越界返回 -1，调用方据此拒绝）。
constexpr int hour_of_cell(int index) { return is_hour_cell(index) ? index : -1; }

// 格编号 → 分钟（只有 is_minute_cell 成立时才有意义；越界返回 -1）。
constexpr int minute_of_cell(int index) {
  return is_minute_cell(index) ? (index - kHourCells) * kMinuteStep : -1;
}

// 分钟 ±1 的**环绕**：59 + 1 → 0，0 − 1 → 59。
// 刻意不跨小时（面板里小时与分钟是两个独立的网格，跨小时会让「点一下就跳到另一个小时」
// 变得无法预期）——但输入框里敲 "24:00" 这类非法值由 clock_hm 的判断拦下，不在本层。
constexpr int step_minute(int minute, int delta) {
  int m = (minute + delta) % 60;
  if (m < 0) m += 60;
  return m;
}

// 面板当前的选择（只存值，不引用任何 GUI 类型）。
struct Selection {
  int hour = 0;    // 0..23
  int minute = 0;  // 0..59
};

// 应用一次格命令后的选择。**这是面板点击逻辑的唯一实现**：绘制层用它决定高亮哪一格，
// 命令层用它算新值，两边不可能跑偏。
// 语义：小时格只改小时（分钟保持不动）、分钟格只改分钟、−1/+1 只动分钟、非法编号原样返回。
constexpr Selection apply_cmd(Selection sel, int index) {
  if (is_hour_cell(index)) {
    sel.hour = hour_of_cell(index);
  } else if (is_minute_cell(index)) {
    sel.minute = minute_of_cell(index);
  } else if (index == kMinuteDown) {
    sel.minute = step_minute(sel.minute, -1);
  } else if (index == kMinuteUp) {
    sel.minute = step_minute(sel.minute, 1);
  }
  return sel;
}

// 网格几何（逻辑单位）。绘制与命中必须共用同一份：分两处算迟早差一两个像素，
// 表现为「点格子边缘没反应」或「高亮框与数字错位」。
struct Rect {
  float x = 0.0f;
  float y = 0.0f;
  float w = 0.0f;
  float h = 0.0f;
};

// 需要几行（count 个格子、每行 columns 个）。
constexpr int rows_needed(int count, int columns) {
  if (columns <= 0 || count <= 0) return 0;
  return (count + columns - 1) / columns;
}

// 第 index 格（在它所属的那块网格里，index 从 0 起）的矩形。
constexpr Rect cell_rect(int index, int columns, float origin_x, float origin_y, float cell_w,
                         float cell_h, float gap_x, float gap_y) {
  Rect r;
  if (index < 0 || columns <= 0) return r;
  const int row = index / columns;
  const int col = index % columns;
  r.x = origin_x + static_cast<float>(col) * (cell_w + gap_x);
  r.y = origin_y + static_cast<float>(row) * (cell_h + gap_y);
  r.w = cell_w;
  r.h = cell_h;
  return r;
}

}  // namespace time_picker_math
}  // namespace gui
