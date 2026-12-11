// 画布视图变换（3.34.0）：把「比视口大的位图」映射到屏幕上的一块视口。
//
// 与 display_math.h / screenshot_math.h 同一约定：**刻意不 include <windows.h>**，
// 只做浮点/整数运算，因此 test/test_canvas_view.cpp 能在无显示器的机器上独立链接验证。
//
// 为什么需要它：长截图拼出来的长图比屏幕高得多，覆盖层要能滚动 + 缩放才能标注。
// 覆盖层原来假设「画布 ≡ 选区 ≡ 虚屏坐标」（zoom=1、pan=0），这里把那个假设
// 参数化，普通截图路径用默认值即完全等价。
//
// 三个必须钉死的语义（错了在离屏截图里看不出来，只有用户滚一下才知道）：
//   · 缩放锚点：Ctrl+滚轮时**光标下面的那个画布点不能动**。否则用户每缩一次手就"跑"了，
//     标注全画在错误的位置上（这是同类实现最常见的错误）。
//   · pan 夹紧：画布比视口大时不许露黑边（黑边会被当成画布内容，用户以为截图缺了一块）；
//     画布比视口小时只能对齐左上，不能居中（居中会让坐标换算随缩放跳变）。
//   · 滚轮步长按**画布像素**算（视口高 / zoom / 4），不是按屏幕像素：放大后一格滚轮
//     滚过的内容量应当一致，否则放大到 4 倍时滚轮快得没法定位。
#pragma once

#include <algorithm>
#include <cmath>

namespace gui::canvas_view {

// 缩放上下限：下限保证长图再长也不会缩到一个像素点（下限处 3 万行只剩 1500px）；
// 上限 8 倍足够看清单个字形，再大就只是模糊放大。
inline constexpr double kMinZoom = 0.05;
inline constexpr double kMaxZoom = 8.0;

struct PointI {
  int x = 0;
  int y = 0;
};

struct RectI {
  int x = 0;
  int y = 0;
  int w = 0;
  int h = 0;
};

// 画布与视口（视口 = 覆盖层窗口客户区，坐标原点在客户区左上）。
struct View {
  int cw = 0;   // 画布宽（像素）
  int ch = 0;   // 画布高（像素）
  int vw = 0;   // 视口宽
  int vh = 0;   // 视口高
  double zoom = 1.0;
  int pan_x = 0;  // 视口左上角对应的画布坐标
  int pan_y = 0;
};

inline int clamp_int(int v, int lo, int hi) {
  return v < lo ? lo : (v > hi ? hi : v);
}

// 视口局部坐标 → 画布坐标。用 floor 而不是四舍五入：同一屏幕像素必须始终落到
// 同一个画布像素上，否则拖动时标注会随亚像素抖动。
inline PointI canvas_at(const View& v, PointI p) {
  const double z = v.zoom > 0.0 ? v.zoom : 1.0;
  PointI out;
  out.x = v.pan_x + static_cast<int>(std::floor(static_cast<double>(p.x) / z));
  out.y = v.pan_y + static_cast<int>(std::floor(static_cast<double>(p.y) / z));
  return out;
}

// 画布坐标 → 视口局部坐标（绘制用）。
inline PointI screen_at(const View& v, PointI c) {
  PointI out;
  out.x = static_cast<int>(std::floor((static_cast<double>(c.x - v.pan_x)) * v.zoom));
  out.y = static_cast<int>(std::floor((static_cast<double>(c.y - v.pan_y)) * v.zoom));
  return out;
}

// 视口能看到的画布范围（画布坐标，已夹进画布边界；夹完可能为 0 宽/高）。
// 绘制时只重采样这一块 —— 整张长图 160MB，每帧全图重采样会把滚动拖到个位数帧率。
inline RectI visible_src(const View& v) {
  const double z = v.zoom > 0.0 ? v.zoom : 1.0;
  RectI r;
  r.x = v.pan_x;
  r.y = v.pan_y;
  r.w = static_cast<int>(std::ceil(static_cast<double>(v.vw) / z));
  r.h = static_cast<int>(std::ceil(static_cast<double>(v.vh) / z));
  if (r.x < 0) {
    r.w += r.x;
    r.x = 0;
  }
  if (r.y < 0) {
    r.h += r.y;
    r.y = 0;
  }
  if (r.x + r.w > v.cw) r.w = v.cw - r.x;
  if (r.y + r.h > v.ch) r.h = v.ch - r.y;
  if (r.w < 0) r.w = 0;
  if (r.h < 0) r.h = 0;
  return r;
}

// 初始视图：按宽度适应视口，**不放大**（长图宽度通常等于选区宽，屏宽放得下就是 1:1），
// 并且回到顶部（用户刚进编辑时应该看到长图的头部，不是上次滚到的位置）。
inline void fit_width(View& v) {
  if (v.cw > 0 && v.vw > 0) {
    const double fit = static_cast<double>(v.vw) / static_cast<double>(v.cw);
    v.zoom = std::min(1.0, fit);
  } else {
    v.zoom = 1.0;
  }
  if (v.zoom < kMinZoom) v.zoom = kMinZoom;
  v.pan_x = 0;
  v.pan_y = 0;
}

// 夹紧 pan：画布比视口大时不许露黑边；比视口小时对齐左上。
inline void clamp_pan(View& v) {
  const double z = v.zoom > 0.0 ? v.zoom : 1.0;
  const double view_w_in_canvas = static_cast<double>(v.vw) / z;
  const double view_h_in_canvas = static_cast<double>(v.vh) / z;
  const int max_x = static_cast<int>(std::floor(static_cast<double>(v.cw) - view_w_in_canvas));
  const int max_y = static_cast<int>(std::floor(static_cast<double>(v.ch) - view_h_in_canvas));
  v.pan_x = max_x > 0 ? clamp_int(v.pan_x, 0, max_x) : 0;
  v.pan_y = max_y > 0 ? clamp_int(v.pan_y, 0, max_y) : 0;
}

// 把画布行 row 放到视口的**上部三分之一**处（进入长图编辑时对准用户刚看的那一段）。
//
// 为什么需要它：长图动辄上万行，编辑器一打开若停在顶部，用户得自己滚几千行回去找
// 刚才那屏 —— 实测这是「标注难用」的主要来源，而不是暂停与否。
// 放上三分之一而不是贴顶：留一点「上面还有内容」的视觉参照，也给工具条让位。
inline void scroll_to_row(View& v, int row) {
  const double z = v.zoom > 0.0 ? v.zoom : 1.0;
  const int margin = static_cast<int>(std::lround(static_cast<double>(v.vh) / z / 3.0));
  v.pan_y = row - margin;
  clamp_pan(v);
}

// 以 anchor（视口局部坐标）为锚缩放：锚点下的画布点保持不动。
// factor > 1 放大、< 1 缩小；结果夹在 [kMinZoom, kMaxZoom] 内（到边界后锚点也不再移动）。
inline void zoom_at(View& v, PointI anchor, double factor) {
  const double old = v.zoom > 0.0 ? v.zoom : 1.0;
  double z = old * factor;
  z = std::max(kMinZoom, std::min(kMaxZoom, z));
  if (z == old) return;
  // 锚点对应的画布坐标（浮点，避免舍入误差在连续缩放中累积）。
  const double cx = static_cast<double>(v.pan_x) + static_cast<double>(anchor.x) / old;
  const double cy = static_cast<double>(v.pan_y) + static_cast<double>(anchor.y) / old;
  v.zoom = z;
  v.pan_x = static_cast<int>(std::floor(cx - static_cast<double>(anchor.x) / z + 0.5));
  v.pan_y = static_cast<int>(std::floor(cy - static_cast<double>(anchor.y) / z + 0.5));
  clamp_pan(v);
}

// 平移（正 dx 向右、正 dy 向下；单位是画布像素）。
inline void pan_by(View& v, int dx, int dy) {
  v.pan_x += dx;
  v.pan_y += dy;
  clamp_pan(v);
}

// 滚轮一格（WHEEL_DELTA = 120）滚过视口高度的 1/4（按画布像素算）。
// 返回**画布像素位移**，正数表示视口向下移动（看到更下面）；向上滚返回负数。
inline int scroll_step(const View& v, int wheel_delta) {
  const double z = v.zoom > 0.0 ? v.zoom : 1.0;
  const double step = (static_cast<double>(v.vh) / z) / 4.0;
  const double lines = static_cast<double>(wheel_delta) / 120.0;
  return -static_cast<int>(std::lround(lines * step));
}

}  // namespace gui::canvas_view
