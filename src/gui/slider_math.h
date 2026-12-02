// 滑块（Slider）像素 ↔ 数值换算纯数学。
//
// 刻意不 include <windows.h>、不依赖 RectF / GDI+ / 任何 GUI 状态：绘制（widgets.cpp）
// 与拖拽（window.cpp）共用同一套换算，并可由 test_slider_math 独立链接回归。
// 这是「按下即跳值、拖到两端不溢出」这条最容易出错的契约的唯一真源。
#pragma once

#include <algorithm>

namespace gui {
namespace slider_math {

// 轨道几何：手柄圆心可走的区间（不是视觉上的细轨矩形，见 track_geometry）。
// 刻意不直接用 widgets.h 的 RectF —— 那会把 <string> 一起拉进纯数学单测。
struct Track {
  float x = 0;
  float y = 0;
  float w = 0;
  float h = 0;
};

// 数值夹取。min >= max 视为「退化区间」（上游把上下限传反或传相等），
// 统一返回 max：宁可停在确定值上，也不要让 NaN / 反直觉值流进滑块与系统调用。
inline float clamp_value(float value, float min, float max) {
  if (!(max > min)) return max;
  return std::clamp(value, min, max);
}

// 数值 → 轨道内归一化比例，恒落在 [0,1]；零跨度返回 0（不能除零）。
inline float ratio_of(float value, float min, float max) {
  if (!(max > min)) return 0.0f;
  return std::clamp((value - min) / (max - min), 0.0f, 1.0f);
}

// 像素 → 数值（拖拽核心）。轨道宽 <= 0 时退回 min，避免 0 除与负宽反向。
// px 落在轨道外时按端点钳制 —— 这同时实现了「按住轨道外沿继续拖动」的手感。
inline float value_from_x(float px, float track_x, float track_w, float min, float max) {
  if (!(max > min)) return min;
  if (!(track_w > 0.0f)) return min;
  const float ratio = std::clamp((px - track_x) / track_w, 0.0f, 1.0f);
  return min + ratio * (max - min);
}

// 手柄圆心横坐标（比例越界同样钳到端点）。
inline float handle_center_x(float track_x, float track_w, float ratio) {
  if (!(track_w > 0.0f)) return track_x;
  return track_x + std::clamp(ratio, 0.0f, 1.0f) * track_w;
}

// 行命中区 → 轨迹：左右各内缩半个手柄，使 ratio=0/1 时手柄完整落在轨道内；
// 垂直居中。行比手柄还窄时宽度钳到 0（宁可不可拖，也不要负宽轨道）。
inline Track track_geometry(float row_x, float row_y, float row_w, float row_h,
                            float track_h, float handle_size) {
  const float inset = std::max(0.0f, handle_size) * 0.5f;
  Track t;
  t.x = row_x + inset;
  t.w = std::max(0.0f, row_w - inset * 2.0f);
  t.h = std::max(0.0f, track_h);
  t.y = row_y + (row_h - t.h) * 0.5f;
  return t;
}

}  // namespace slider_math
}  // namespace gui
