// DPI 缩放纯数学。
//
// 刻意不 include <windows.h>，也不依赖任何 GUI 状态：这样 test_dpi_math 可以
// 独立链接运行（不必拉 user32 / gdiplus），把「缩放换算」这一最容易出错的部分
// 变成可回归的纯函数。
#pragma once

#include <cmath>

namespace gui {
namespace dpi_math {

// 基准 DPI。项目里所有布局常量（kWindowW / kNavW / kContentPadX …）以及
// widgets.cpp 的字号，都是以它为基准书写的「逻辑单位」。
constexpr unsigned kBaseDpi = 96;

// DPI → 缩放系数。96→1.0，120→1.25，144→1.5，192→2.0，240→2.5
inline float scale_from_dpi(unsigned dpi) {
  if (dpi == 0) return 1.0f;
  return static_cast<float>(dpi) / static_cast<float>(kBaseDpi);
}

// 逻辑单位 → 物理像素。四舍五入到最近整数像素：
// 截断（static_cast<int>）在 1.5 / 2.5 倍下会让右、下边缘残留一像素缝隙。
inline int to_physical(float logical, float scale) {
  return static_cast<int>(std::lround(logical * scale));
}

// 物理像素 → 逻辑单位（鼠标坐标反向换算用）。
inline float to_logical(int physical, float scale) {
  if (scale <= 0.0f) return static_cast<float>(physical);
  return static_cast<float>(physical) / scale;
}

// 夹取到合理范围，挡住 GetDpiForWindow / GetDpiForSystem 的异常返回值，
// 避免一个离谱的 DPI 把布局放大到不可见。
inline unsigned clamp_dpi(unsigned dpi) {
  if (dpi < 48) return 48;
  if (dpi > 480) return 480;
  return dpi;
}

}  // namespace dpi_math
}  // namespace gui
