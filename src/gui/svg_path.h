// 轻量 SVG path 解析器（3.36.0）：把 Lucide 等开源图标库的 path `d` 数据展平成折线。
//
// 与 gui/icons.cpp 里的迷你解析器分开：那套只支持 M/L/H/V/A/Z，用来画主窗口图标；
// 截图工具栏改用 Lucide 后需要 C/S/Q/T 曲线与相对指令，这里补全 SVG 1.1 的路径语法。
// 刻意不依赖 windows.h / GDI+，可在单测里直接验证每条图标路径都能解析出有效几何。
#pragma once

#include <string>
#include <utility>
#include <vector>

namespace gui::svg_path {

using Point = std::pair<float, float>;
using Polyline = std::vector<Point>;
using Polylines = std::vector<Polyline>;

struct Bounds {
  float min_x = 0.0f;
  float min_y = 0.0f;
  float max_x = 0.0f;
  float max_y = 0.0f;
  bool valid = false;
};

// 解析 path 数据（坐标系即 viewBox 坐标系，不做平移/缩放）。
Polylines parse(const std::string& d);

// 返回路径实际几何包围盒。Lucide 图标虽然共用 24×24 viewBox，内部留白不同，
// 绘制器用它把视觉轮廓归一到同一尺寸，避免房子、齿轮、扫描框看起来大小不一。
Bounds bounds(const Polylines& paths);

}  // namespace gui::svg_path
