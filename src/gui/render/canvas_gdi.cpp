// GDI+ Canvas：把现有 widgets.cpp 的绘制语义包装成可替换后端。
#include "gui/render/canvas.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include <objbase.h>
#include <windows.h>
#include <gdiplus.h>

#include "gui/dpi.h"
#include "gui/render/gdi_font_cache.h"
#include "gui/svg_path.h"

namespace gui::render {

namespace {

Gdiplus::Graphics* graphics(void* p) {
  return static_cast<Gdiplus::Graphics*>(p);
}

Gdiplus::Color to_gp(const Color& c) {
  return Gdiplus::Color::MakeARGB(c.a, c.r, c.g, c.b);
}

std::wstring to_wide(const std::string& s) {
  if (s.empty()) return std::wstring();
  const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
  if (n <= 0) return std::wstring();
  std::wstring out(static_cast<std::size_t>(n), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
  return out;
}

void rounded_path(Gdiplus::GraphicsPath& path, const CanvasRect& r, float radius) {
  const float d = std::min({radius * 2.0f, r.w, r.h});
  if (d <= 0.0f) return;
  path.AddArc(r.x, r.y, d, d, 180, 90);
  path.AddArc(r.x + r.w - d, r.y, d, d, 270, 90);
  path.AddArc(r.x + r.w - d, r.y + r.h - d, d, d, 0, 90);
  path.AddArc(r.x, r.y + r.h - d, d, d, 90, 90);
  path.CloseFigure();
}

// 图标路径缓存：path_d 来自 icons.h 的字符串字面量（地址稳定），按地址缓存即可。
const svg_path::Polylines& cached_polys(const char* path_d) {
  using Cache = std::unordered_map<const char*, std::shared_ptr<svg_path::Polylines>>;
  static Cache cache;
  auto it = cache.find(path_d);
  if (it != cache.end()) return *it->second;
  auto parsed = std::make_shared<svg_path::Polylines>(svg_path::parse(path_d));
  auto& slot = cache[path_d];
  slot = parsed;
  return *parsed;
}

class GdiCanvas final : public Canvas {
 public:
  explicit GdiCanvas(void* target)
      : target_(graphics(target)),
        measure_bitmap_(1, 1, PixelFormat32bppARGB),
        measure_graphics_(&measure_bitmap_) {
    apply_measure_hint();
  }

  bool valid() const override { return target_ != nullptr; }

  void clear(const Color& color) override {
    if (target_) target_->Clear(to_gp(color));
  }

  void fill_rect(const CanvasRect& r, const Color& color) override {
    if (!target_) return;
    Gdiplus::SolidBrush brush(to_gp(color));
    target_->FillRectangle(&brush, Gdiplus::RectF(r.x, r.y, r.w, r.h));
  }

  void fill_rounded_rect(const CanvasRect& r, const Color& color, float radius) override {
    if (!target_) return;
    Gdiplus::GraphicsPath path;
    rounded_path(path, r, radius);
    if (path.GetPointCount() == 0) {
      fill_rect(r, color);
      return;
    }
    Gdiplus::SolidBrush brush(to_gp(color));
    target_->FillPath(&brush, &path);
  }

  void stroke_rounded_rect(const CanvasRect& r, const Color& color, float radius,
                           float width) override {
    if (!target_) return;
    Gdiplus::GraphicsPath path;
    rounded_path(path, r, radius);
    if (path.GetPointCount() == 0) {
      Gdiplus::Pen pen(to_gp(color), width);
      target_->DrawRectangle(&pen, Gdiplus::RectF(r.x, r.y, r.w, r.h));
      return;
    }
    Gdiplus::Pen pen(to_gp(color), width);
    target_->DrawPath(&pen, &path);
  }

  void draw_line(float x1, float y1, float x2, float y2, const Color& color,
                 float width) override {
    if (!target_) return;
    Gdiplus::Pen pen(to_gp(color), width);
    target_->DrawLine(&pen, Gdiplus::PointF(x1, y1), Gdiplus::PointF(x2, y2));
  }

  void push_clip(const CanvasRect&) override {}
  void pop_clip() override {}

  void draw_text(const std::string& utf8, float x, float y, FontRole font,
                 const Color& color, bool vcenter_in, float line_h) override {
    if (!target_ || utf8.empty()) return;
    Gdiplus::Font* f = cached_gdi_font(static_cast<int>(font));
    Gdiplus::RectF bounds;
    const std::wstring text = to_wide(utf8);
    target_->MeasureString(text.c_str(), -1, f, Gdiplus::PointF(0, 0), &bounds);
    if (vcenter_in && line_h > 0) y += (line_h - bounds.Height) / 2.0f;
    Gdiplus::SolidBrush brush(to_gp(color));
    target_->DrawString(text.c_str(), -1, f, Gdiplus::PointF(x, y), &brush);
  }

  TextMetrics measure_text(const std::string& utf8, FontRole font) override {
    if (utf8.empty()) return {};
    // DPI 可能在窗口拖到另一块屏时变化；测量面必须与绘制面用同一条提示规则，
    // 否则 ellipsize 会认为放得下、实际却画越界（3.14.x 性能监控页的旧问题）。
    apply_measure_hint();
    Gdiplus::RectF bounds;
    measure_graphics_.MeasureString(to_wide(utf8).c_str(), -1,
                                    cached_gdi_font(static_cast<int>(font)),
                                    Gdiplus::PointF(0, 0), &bounds);
    return {bounds.Width, bounds.Height};
  }

  void draw_icon(const char* path_d, float cx, float cy, float size, const Color& color,
                 float stroke) override {
    if (!target_ || !path_d) return;
    const auto& polys = cached_polys(path_d);
    const auto box = svg_path::bounds(polys);
    if (!box.valid) return;
    const float width = std::max(0.001f, box.max_x - box.min_x);
    const float height = std::max(0.001f, box.max_y - box.min_y);
    const float s = size / std::max(width, height);
    const float org_x = cx - (box.min_x + width * 0.5f) * s;
    const float org_y = cy - (box.min_y + height * 0.5f) * s;
    Gdiplus::Pen pen(to_gp(color), std::max(0.75f, stroke * s));
    pen.SetLineJoin(Gdiplus::LineJoinRound);
    pen.SetStartCap(Gdiplus::LineCapRound);
    pen.SetEndCap(Gdiplus::LineCapRound);
    for (const auto& poly : polys) {
      if (poly.size() < 2) continue;
      std::vector<Gdiplus::PointF> pts;
      pts.reserve(poly.size());
      for (const auto& pt : poly) {
        pts.push_back(Gdiplus::PointF(org_x + pt.first * s, org_y + pt.second * s));
      }
      target_->DrawLines(&pen, pts.data(), static_cast<INT>(pts.size()));
    }
  }

 private:
  void apply_measure_hint() {
    const int hint = dpi::scale() >= 1.5f ? 1 : 0;
    if (hint == measure_hint_) return;
    measure_hint_ = hint;
    measure_graphics_.SetTextRenderingHint(hint == 1 ? Gdiplus::TextRenderingHintAntiAlias
                                                     : Gdiplus::TextRenderingHintClearTypeGridFit);
  }

  Gdiplus::Graphics* target_ = nullptr;
  Gdiplus::Bitmap measure_bitmap_;
  Gdiplus::Graphics measure_graphics_;
  int measure_hint_ = -1;
};

}  // namespace

std::unique_ptr<Canvas> make_gdi_canvas(void* gdiplus_graphics) {
  return std::make_unique<GdiCanvas>(gdiplus_graphics);
}

}  // namespace gui::render
