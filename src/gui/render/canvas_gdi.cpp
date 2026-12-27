// GDI+ Canvas：把现有 widgets.cpp 的绘制语义包装成可替换后端。
#include "gui/render/canvas.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include <objbase.h>
#include <windows.h>
#include <gdiplus.h>

#include "gui/dpi.h"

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

class GdiCanvas final : public Canvas {
 public:
  explicit GdiCanvas(void* target)
      : target_(graphics(target)),
        measure_bitmap_(1, 1, PixelFormat32bppARGB),
        measure_graphics_(&measure_bitmap_) {
    apply_measure_hint();
    for (std::size_t i = 0; i < fonts_.size(); ++i) {
      const FontSpec spec = font_spec(static_cast<int>(i));
      fonts_[i] = new Gdiplus::Font(spec.family, spec.size,
                                    spec.bold ? Gdiplus::FontStyleBold : Gdiplus::FontStyleRegular,
                                    Gdiplus::UnitPixel);
    }
  }

  ~GdiCanvas() override {
    for (auto*& f : fonts_) {
      delete f;
      f = nullptr;
    }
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

  void draw_text(const std::string& utf8, float x, float y, FontRole font,
                 const Color& color) override {
    if (!target_ || utf8.empty()) return;
    Gdiplus::SolidBrush brush(to_gp(color));
    const std::wstring text = to_wide(utf8);
    target_->DrawString(text.c_str(), -1, cached_font(font), Gdiplus::PointF(x, y), &brush);
  }

  TextMetrics measure_text(const std::string& utf8, FontRole font) override {
    if (utf8.empty()) return {};
    // DPI 可能在窗口拖到另一块屏时变化；测量面必须与绘制面用同一条提示规则，
    // 否则 ellipsize 会认为放得下、实际却画越界（3.14.x 性能监控页的旧问题）。
    apply_measure_hint();
    Gdiplus::RectF bounds;
    measure_graphics_.MeasureString(to_wide(utf8).c_str(), -1, cached_font(font),
                                    Gdiplus::PointF(0, 0), &bounds);
    return {bounds.Width, bounds.Height};
  }

 private:
  Gdiplus::Font* cached_font(FontRole font) {
    const auto idx = static_cast<std::size_t>(static_cast<int>(font));
    return idx < fonts_.size() ? fonts_[idx] : fonts_[0];
  }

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
  std::vector<Gdiplus::Font*> fonts_ =
      std::vector<Gdiplus::Font*>(static_cast<std::size_t>(FontRole::Count), nullptr);
};

}  // namespace

std::unique_ptr<Canvas> make_gdi_canvas(void* gdiplus_graphics) {
  return std::make_unique<GdiCanvas>(gdiplus_graphics);
}

}  // namespace gui::render
