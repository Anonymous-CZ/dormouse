// 原生 EDIT 控件在页面外框内的摆放纯数学。
//
// 刻意不 include <windows.h>、不依赖 RectF / GDI+：摆放层（edit_fields.cpp）用同一套换算
// 产出 SetWindowPos 用的矩形，并可由 test_edit_math 独立链接回归。
//
// 为什么需要它（理解这段才能改对）：
//   1. 原生 EDIT 是**不透明子窗口**，历来与外框同尺寸，因此把页面用 draw_rounded_stroke
//      画的圆角描边整个盖住了 —— 用户看到的「多层级立体效果」其实是 WS_EX_CLIENTEDGE。
//      去掉立体边后必须让控件比外框小一圈，否则会变成「完全没有边框」。
//   2. 单行 EDIT 的 EM_SETRECT 无效（只对多行生效），垂直居中只能靠「把控件高度收到字体
//      行高附近 + 在框内居中」。这要求控件底色 = 卡片色，否则会露出一条白色窄带。
//   3. 这些症状（边框被盖掉、文字贴上沿、控件溢出卡片）**离屏截图看不到**
//      （--screenshot 只画 GDI+ 主窗口，不含子窗口），所以契约必须在纯函数层钉死。
#pragma once

#include <algorithm>

namespace gui {
namespace edit_math {

// 控件矩形（逻辑单位；与 widgets.h 的 RectF 同构，但不引用它以免把 <string> 拉进单测）。
struct ControlBox {
  float x = 0.0f;
  float y = 0.0f;
  float w = 0.0f;
  float h = 0.0f;
};

// 外框矩形 + 字体行高 → 控件矩形。
//
// 水平：左右各内缩 inset_x（默认 2px，刚好避开外框的 1px 描边与抗锯齿）。
//       文字左内边距不靠这里给 —— 那会让左侧出现点击死区，改用 EM_SETMARGINS。
// 垂直：控件高 = 行高 + 上下各 vpad 的内部留白，再在框内居中；行高比框还高时钳到框高。
// 退化：宽度不足两个内缩、或外框尺寸为 0/负时，尺寸钳到非负 —— 绝不给 SetWindowPos 传负值。
// 兜底：行高未测到（<= 0，字体未建或 GetTextMetrics 失败）时退化为占满框高，
//       而不是退化成 2px 细条（后者会让输入框看起来「没了」）。
inline ControlBox control_box(float frame_x, float frame_y, float frame_w, float frame_h,
                              float text_h, float inset_x = 2.0f, float vpad = 1.0f) {
  const float ix = std::max(0.0f, inset_x);
  const float pad = std::max(0.0f, vpad);
  const float max_h = std::max(0.0f, frame_h);

  ControlBox box;
  box.x = frame_x + ix;
  box.w = std::max(0.0f, frame_w - ix * 2.0f);
  const float line = text_h > 0.0f ? text_h : max_h;
  box.h = std::min(max_h, line + pad * 2.0f);
  box.y = frame_y + (frame_h - box.h) * 0.5f;
  return box;
}

}  // namespace edit_math
}  // namespace gui
