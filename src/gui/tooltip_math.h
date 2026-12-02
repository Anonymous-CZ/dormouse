// 悬浮提示（tooltip）气泡落位纯数学。
//
// 刻意不 include <windows.h>、不依赖 RectF / GDI+ / 任何 GUI 状态：绘制层
// （overlays.cpp）用同一套换算产出气泡左上角，并可由 test_tooltip_math 独立链接回归。
//
// 为什么值得单独抽头单测：软件控制页的行内按钮紧贴卡片右缘（整组按钮右端收在
// 内边距 18px 处），是「气泡最容易越出窗口」的位置；而「贴右缘时往内收多少、
// 下方放不下时是翻上去还是贴底」这类边界一旦写错，表现为气泡被窗口切掉或盖住
// 被指控件 —— 靠眼看截图很难覆盖全部边界，因此在纯函数层钉死。
#pragma once

namespace gui {
namespace tooltip_math {

// 气泡与锚点的间距、距客户区边缘的安全内边距（逻辑单位）。
constexpr float kGap = 8.0f;
constexpr float kPad = 8.0f;

// 气泡左上角。与 widgets.h 的 RectF 同构，但刻意不引用它（那会把 <string> 拉进单测）。
struct Point {
  float x = 0.0f;
  float y = 0.0f;
};

// 锚点矩形 + 气泡尺寸 + 客户区尺寸 → 气泡左上角。
//
// 规则（顺序即优先级，改这里必须同步改 test_tooltip_math）：
//   1. 默认放在锚点下方、水平与锚点居中对齐；
//   2. 下方放不下时优先翻到锚点上方（上方的气泡更靠近视线，且不会挡住下方内容）；
//      上方也放不下（锚点贴着顶部或客户区太矮）则保持下方，交给第 3 步贴底钳制；
//   3. 先按「右下上限」收，再按「左上下限」兜底。顺序不可反 —— 客户区比气泡还小时，
//      上限会算出负数，靠下限兜回 pad 才能保证返回值恒非负（否则气泡跑到窗口外，
//      肉眼表现为「提示不出现」）。
inline Point place(float anchor_x, float anchor_y, float anchor_w, float anchor_h,
                   float tip_w, float tip_h, float client_w, float client_h,
                   float gap = kGap, float pad = kPad) {
  Point p;
  p.x = anchor_x + (anchor_w - tip_w) * 0.5f;
  p.y = anchor_y + anchor_h + gap;

  if (p.y + tip_h > client_h - pad) {
    const float above = anchor_y - gap - tip_h;
    if (above >= pad) p.y = above;
  }

  const float max_x = client_w - pad - tip_w;
  const float max_y = client_h - pad - tip_h;
  if (p.x > max_x) p.x = max_x;
  if (p.y > max_y) p.y = max_y;
  if (p.x < pad) p.x = pad;
  if (p.y < pad) p.y = pad;
  return p;
}

}  // namespace tooltip_math
}  // namespace gui
