// 截图工具栏按钮次序与数字快捷键映射的**唯一真源**（3.36.0）。
//
// 覆盖层（普通截图）与长截图会话共用这份表：两处各写一份次序，用户就会看到
// 「普通截图里画笔在第二个、长截图里却在第五个」这种漂移。
//
// 约定：
//   · kPointer 表示「移动 / 选择」指针按钮，其余值是 annot_math::Tool 的整数索引；
//   · 数组从左到右就是工具栏上的视觉次序；
//   · Ctrl+1..9 按**视觉位置**映射（第 1 个按钮 = Ctrl+1），所以截图工具条里
//     最左侧的四向移动按钮正是 Ctrl+1，不再像旧版那样是第二格的矩形。
//   · 当前次序：指针 → 矩形 → 箭头 → 椭圆 → 直线 → 画笔 → 荧光笔 → 马赛克 →
//     文字 → 序号 → 聚光灯 → 放大（画笔与箭头两枚按钮的 Ctrl 键位随之对调）。
#pragma once

#include "gui/annot_math.h"

namespace gui::shot_toolbar {

inline constexpr int kPointer = -1;
inline constexpr int kBarOrderCount = 1 + annot_math::kToolCount;
inline constexpr int kBarHotkeyCount = 9;  // Ctrl+1..9

inline constexpr int kBarOrder[kBarOrderCount] = {
    kPointer,
    static_cast<int>(annot_math::Tool::Rect),
    static_cast<int>(annot_math::Tool::Arrow),
    static_cast<int>(annot_math::Tool::Ellipse),
    static_cast<int>(annot_math::Tool::Line),
    static_cast<int>(annot_math::Tool::Pen),
    static_cast<int>(annot_math::Tool::Marker),
    static_cast<int>(annot_math::Tool::Mosaic),
    static_cast<int>(annot_math::Tool::Text),
    static_cast<int>(annot_math::Tool::Number),
    static_cast<int>(annot_math::Tool::Spot),
    static_cast<int>(annot_math::Tool::Lens),
};

// 视觉序号（0 起）→ 指针(-1) 或 Tool 索引。Hotkey/绘制/命中共用。
inline constexpr int bar_order_at(int index) {
  return (index >= 0 && index < kBarOrderCount) ? kBarOrder[index] : kPointer;
}

// Ctrl+1..9 的第 index 个（0 = Ctrl+1）→ 指针(-1) 或 Tool 索引。
inline constexpr int hotkey_target(int index) {
  return (index >= 0 && index < kBarHotkeyCount) ? kBarOrder[index] : kPointer;
}

// 某个指针/Tool 在工具条里的视觉序号；找不到返回 -1。
inline constexpr int order_index_of(int target) {
  for (int i = 0; i < kBarOrderCount; ++i) {
    if (kBarOrder[i] == target) return i;
  }
  return -1;
}

}  // namespace gui::shot_toolbar
