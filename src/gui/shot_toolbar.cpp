// 截图工具栏图标实现（3.36.0）：改用开源图标库 Lucide 的 24×24 矢量路径。
//
// 早年这里按 GDI+ 几何逐个手画（用户反馈轮廓不准、图标含义不清），现已全部替换为
// Lucide（lucide-static 1.94.0，ISC / 部分 Feather 派生 MIT）。路径数据在
// gui/lucide_icons.h，解析器在 gui/svg_path.cpp，本文件只负责按工具栏格子缩放、
// 描边并绘制；普通截图覆盖层与长截图会话仍共用这一份实现。
#include "gui/shot_toolbar.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

// gdiplus.h 依赖 PROPID / IStream（PropertyItem 的定义）—— 必须在它之前引入
// objbase.h + windows.h，否则 MSVC 下是「PROPID 未定义」（与 screenshot/annot.cpp 同一条）。
#include <objbase.h>
#include <windows.h>

#include <gdiplus.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

#include "gui/annot_math.h"
#include "gui/lucide_icons.h"
#include "gui/svg_path.h"
#include "gui/theme.h"
#include "gui/ui_ids.h"

namespace gui::shot_toolbar {
namespace {

Gdiplus::Color gp(const Color& c, BYTE alpha = 255) {
  return Gdiplus::Color(alpha, c.r, c.g, c.b);
}

// Lucide 默认 24×24 viewBox、stroke-width=2、圆头圆角。图标内容本身在 2..22 之间留了
// 2 单位余量，所以把 viewBox 渲染成格子的 70% 时，实际可见范围约等于旧手绘图标的
// 0.6 倍格宽（20×20 手绘里 s=0.30 格宽），在 30px 与 24px 两档按钮里都保持同样留白。
constexpr float kLucideViewBox = 24.0f;
constexpr float kLucideBoxRatio = 0.70f;
constexpr float kLucideStroke = 2.0f;

const char* path_for_slot(int slot) {
  if (slot == kOverlaySlotPointer) return lucide_icons::MOVE;
  const int tool = slot - kOverlaySlotToolFirst;
  if (slot >= kOverlaySlotToolFirst && tool >= 0 && tool < annot_math::kToolCount) {
    switch (static_cast<annot_math::Tool>(tool)) {
      case annot_math::Tool::Rect:
        return lucide_icons::SQUARE;
      case annot_math::Tool::Ellipse:
        return lucide_icons::CIRCLE;
      case annot_math::Tool::Line:
        return lucide_icons::SLASH;
      case annot_math::Tool::Arrow:
        return lucide_icons::ARROW_UP_RIGHT;
      case annot_math::Tool::Pen:
        return lucide_icons::PENCIL;
      case annot_math::Tool::Marker:
        return lucide_icons::HIGHLIGHTER;
      case annot_math::Tool::Mosaic:
        return lucide_icons::GRID_3X3;
      case annot_math::Tool::Text:
        return lucide_icons::TYPE;
      case annot_math::Tool::Number:
        return lucide_icons::CIRCLE;  // 序号：圆圈 + 数字，数字在下面单独叠画
      case annot_math::Tool::Spot:
        return lucide_icons::CIRCLE_DOT;
      case annot_math::Tool::Lens:
        return lucide_icons::ZOOM_IN;
      default:
        return nullptr;
    }
  }
  switch (slot) {
    case kOverlaySlotUndo:
      return lucide_icons::UNDO_2;
    case kOverlaySlotRedo:
      return lucide_icons::REDO_2;
    case kOverlaySlotCopy:
      return lucide_icons::COPY;
    case kOverlaySlotSave:
      return lucide_icons::SAVE;
    case kOverlaySlotPin:
      return lucide_icons::PIN;
    case kOverlaySlotClose:
      return lucide_icons::X;
    case kOverlaySlotClear:
      return lucide_icons::TRASH_2;
    case kOverlaySlotCrop:
      return lucide_icons::CROP;
    case kOverlaySlotDone:
      return lucide_icons::CHECK;
    default:
      return nullptr;
  }
}

// 每个槽位的折线只解析一次。Lucide 路径坐标是 viewBox 单位，GDI+ 绘制时再缩放。
const svg_path::Polylines& cached_polys(int slot) {
  static std::array<svg_path::Polylines, kOverlaySlotDone + 1> cache;
  static std::array<bool, kOverlaySlotDone + 1> ready{};
  if (slot < 0 || slot > kOverlaySlotDone) {
    static const svg_path::Polylines kEmpty;
    return kEmpty;
  }
  const std::size_t idx = static_cast<std::size_t>(slot);
  if (!ready[idx]) {
    const char* d = path_for_slot(slot);
    if (d != nullptr) cache[idx] = svg_path::parse(d);
    ready[idx] = true;
  }
  return cache[idx];
}

void draw_lucide_paths(Gdiplus::Graphics& gfx, int slot, const RectF& r, const Color& color) {
  const svg_path::Polylines& polys = cached_polys(slot);
  if (polys.empty()) return;

  const float cell = std::min(r.w, r.h);
  const float scale = cell * kLucideBoxRatio / kLucideViewBox;
  const float ox = r.x + r.w * 0.5f - (kLucideViewBox * 0.5f) * scale;
  const float oy = r.y + r.h * 0.5f - (kLucideViewBox * 0.5f) * scale;

  Gdiplus::Pen pen(gp(color), std::max(1.0f, kLucideStroke * scale));
  pen.SetLineCap(Gdiplus::LineCapRound, Gdiplus::LineCapRound, Gdiplus::DashCapRound);
  pen.SetLineJoin(Gdiplus::LineJoinRound);

  std::vector<Gdiplus::PointF> pts;
  for (const svg_path::Polyline& poly : polys) {
    if (poly.size() < 2) continue;
    pts.clear();
    pts.reserve(poly.size());
    for (const svg_path::Point& p : poly) {
      pts.emplace_back(ox + p.first * scale, oy + p.second * scale);
    }
    gfx.DrawLines(&pen, pts.data(), static_cast<INT>(pts.size()));
  }
}

}  // namespace

void draw_glyph(void* gfx_ptr, int slot, const RectF& r, const Color& color) {
  if (gfx_ptr == nullptr) return;
  Gdiplus::Graphics& gfx = *static_cast<Gdiplus::Graphics*>(gfx_ptr);
  if (slot < 0 || slot > kOverlaySlotDone) return;

  // 颜色 / 线宽由覆盖层直接画色块与圆点，不走字形绘制。
  if (slot >= kOverlaySlotColorFirst && slot < kOverlaySlotColorFirst + kOverlaySlotColorCount) {
    return;
  }
  if (slot >= kOverlaySlotThicknessFirst &&
      slot < kOverlaySlotThicknessFirst + kOverlaySlotThicknessCount) {
    return;
  }

  draw_lucide_paths(gfx, slot, r, color);

  // 序号工具：Lucide circle 做外圈，中间仍叠一个「1」。
  if (slot == kOverlaySlotToolFirst + static_cast<int>(annot_math::Tool::Number)) {
    const float cx = r.x + r.w * 0.5f;
    const float cy = r.y + r.h * 0.5f;
    const float h = std::min(r.w, r.h) * 0.38f;
    const float tw = measure_text("1", 5);
    draw_text(&gfx, "1", cx - tw * 0.5f, cy - h * 0.5f, 5, color, true, h);
  }
}

}  // namespace gui::shot_toolbar
