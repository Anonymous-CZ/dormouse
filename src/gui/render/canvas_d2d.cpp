// Direct2D + DirectWrite Canvas：最小可用后端，供阶段 2 的页面迁移做像素对照。
//
// 这里刻意用 DC render target（不是 HwndRenderTarget）：主窗口当前已经是
// 「内存 DC 双缓冲 + BitBlt」的结构，DC target 能直接绑定同一块位图，不要求改窗口
// 生命周期。失败路径全部返回 valid()==false，调用方继续走 GDI+。
#include "gui/render/canvas.h"

#include <algorithm>
#include <cfloat>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include "gui/svg_path.h"

namespace gui::render {

namespace {

using Microsoft::WRL::ComPtr;

struct SharedD2dResources {
  ComPtr<ID2D1Factory> d2d_factory;
  ComPtr<IDWriteFactory> dwrite_factory;
  ComPtr<ID2D1DCRenderTarget> target;
  ComPtr<ID2D1SolidColorBrush> brush;
  std::vector<ComPtr<IDWriteTextFormat>> formats =
      std::vector<ComPtr<IDWriteTextFormat>>(static_cast<std::size_t>(FontRole::Count));
  bool initialized = false;
};

SharedD2dResources& shared_resources_storage() {
  thread_local SharedD2dResources resources;
  return resources;
}

SharedD2dResources& shared_resources() {
  auto& resources = shared_resources_storage();
  if (resources.initialized) return resources;

  HRESULT hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED,
                                 resources.d2d_factory.GetAddressOf());
  if (FAILED(hr) || !resources.d2d_factory) return resources;
  hr = DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                           reinterpret_cast<IUnknown**>(resources.dwrite_factory.GetAddressOf()));
  if (FAILED(hr) || !resources.dwrite_factory) return resources;

  for (std::size_t i = 0; i < resources.formats.size(); ++i) {
    const FontSpec spec = font_spec(static_cast<int>(i));
    hr = resources.dwrite_factory->CreateTextFormat(
        spec.family, nullptr, spec.bold ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, spec.size, L"zh-cn",
        resources.formats[i].GetAddressOf());
    if (FAILED(hr) || !resources.formats[i]) return resources;
    resources.formats[i]->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    resources.formats[i]->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    resources.formats[i]->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
  }
  resources.initialized = true;
  return resources;
}

void discard_shared_resources() {
  auto& resources = shared_resources_storage();
  resources.target.Reset();
  resources.brush.Reset();
  for (auto& format : resources.formats) format.Reset();
  resources.dwrite_factory.Reset();
  resources.d2d_factory.Reset();
  resources.initialized = false;
}

std::wstring to_wide(const std::string& s) {
  if (s.empty()) return std::wstring();
  const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
  if (n <= 0) return std::wstring();
  std::wstring out(static_cast<std::size_t>(n), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
  return out;
}

D2D1_COLOR_F to_d2d(const Color& c) {
  return D2D1::ColorF(static_cast<float>(c.r) / 255.0f, static_cast<float>(c.g) / 255.0f,
                      static_cast<float>(c.b) / 255.0f, static_cast<float>(c.a) / 255.0f);
}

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

class D2dCanvas final : public Canvas {
 public:
  D2dCanvas(void* hdc, int width, int height, float scale) {
    if (hdc == nullptr || width <= 0 || height <= 0) return;
    auto& shared = shared_resources();
    if (!shared.initialized) return;
    resources_ = &shared;

    const D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.0f, 96.0f,
        D2D1_RENDER_TARGET_USAGE_NONE, D2D1_FEATURE_LEVEL_DEFAULT);
    if (!shared.target) {
      HRESULT hr = shared.d2d_factory->CreateDCRenderTarget(&props, shared.target.GetAddressOf());
      if (FAILED(hr) || !shared.target) return;
    }
    if (!shared.brush) {
      HRESULT hr = shared.target->CreateSolidColorBrush(
          D2D1::ColorF(D2D1::ColorF::Black), shared.brush.GetAddressOf());
      if (FAILED(hr) || !shared.brush) return;
    }
    target_ = shared.target.Get();
    brush_ = shared.brush.Get();

    RECT rc{0, 0, width, height};
    HRESULT hr = target_->BindDC(static_cast<HDC>(hdc), &rc);
    if (FAILED(hr)) return;

    const float s = scale > 0.0f ? scale : 1.0f;
    target_->SetTransform(D2D1::Matrix3x2F::Scale(s, s));
    target_->BeginDraw();
    drawing_ = true;
    valid_ = true;
  }

  ~D2dCanvas() override {
    if (drawing_ && target_) {
      const HRESULT hr = target_->EndDraw();
      if (hr == D2DERR_RECREATE_TARGET && resources_) {
        resources_->target.Reset();
        resources_->brush.Reset();
      }
    }
  }

  bool valid() const override { return valid_; }

  void clear(const Color& color) override {
    if (valid_) target_->Clear(to_d2d(color));
  }

  void fill_rect(const CanvasRect& r, const Color& color) override {
    if (!valid_) return;
    brush_->SetColor(to_d2d(color));
    target_->FillRectangle(D2D1::RectF(r.x, r.y, r.x + r.w, r.y + r.h), brush_);
  }

  void fill_rounded_rect(const CanvasRect& r, const Color& color, float radius) override {
    if (!valid_) return;
    brush_->SetColor(to_d2d(color));
    const float d = std::min({radius * 2.0f, r.w, r.h});
    if (d <= 0.0f) {
      fill_rect(r, color);
      return;
    }
    target_->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(r.x, r.y, r.x + r.w, r.y + r.h), d / 2.0f, d / 2.0f),
        brush_);
  }

  void stroke_rounded_rect(const CanvasRect& r, const Color& color, float radius,
                           float width) override {
    if (!valid_) return;
    brush_->SetColor(to_d2d(color));
    const float d = std::min({radius * 2.0f, r.w, r.h});
    if (d <= 0.0f) {
      target_->DrawRectangle(D2D1::RectF(r.x, r.y, r.x + r.w, r.y + r.h), brush_, width);
      return;
    }
    target_->DrawRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(r.x, r.y, r.x + r.w, r.y + r.h), d / 2.0f, d / 2.0f),
        brush_, width);
  }

  void draw_line(float x1, float y1, float x2, float y2, const Color& color,
                 float width) override {
    if (!valid_) return;
    brush_->SetColor(to_d2d(color));
    target_->DrawLine(D2D1::Point2F(x1, y1), D2D1::Point2F(x2, y2), brush_, width);
  }

  void push_clip(const CanvasRect& r) override {
    if (!valid_) return;
    target_->PushAxisAlignedClip(D2D1::RectF(r.x, r.y, r.x + r.w, r.y + r.h),
                                 D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
  }

  void pop_clip() override {
    if (!valid_) return;
    target_->PopAxisAlignedClip();
  }

  void draw_text(const std::string& utf8, float x, float y, FontRole font,
                 const Color& color, bool vcenter_in, float line_h) override {
    if (!valid_ || utf8.empty()) return;
    ComPtr<IDWriteTextLayout> layout;
    if (!make_layout(utf8, font, layout)) return;
    if (vcenter_in && line_h > 0) {
      DWRITE_TEXT_METRICS metrics{};
      if (SUCCEEDED(layout->GetMetrics(&metrics))) {
        y += (line_h - metrics.height) / 2.0f;
      }
    }
    brush_->SetColor(to_d2d(color));
    target_->DrawTextLayout(D2D1::Point2F(x, y), layout.Get(), brush_,
                            D2D1_DRAW_TEXT_OPTIONS_NONE);
  }

  TextMetrics measure_text(const std::string& utf8, FontRole font) override {
    if (!valid_ || utf8.empty()) return {};
    ComPtr<IDWriteTextLayout> layout;
    if (!make_layout(utf8, font, layout)) return {};
    DWRITE_TEXT_METRICS metrics{};
    if (FAILED(layout->GetMetrics(&metrics))) return {};
    return {metrics.width, metrics.height};
  }

  void draw_icon(const char* path_d, float cx, float cy, float size, const Color& color,
                 float stroke) override {
    if (!valid_ || !path_d) return;
    const auto& polys = cached_polys(path_d);
    const auto box = svg_path::bounds(polys);
    if (!box.valid) return;
    const float geom_w = std::max(0.001f, box.max_x - box.min_x);
    const float geom_h = std::max(0.001f, box.max_y - box.min_y);
    const float s = size / std::max(geom_w, geom_h);
    const float org_x = cx - (box.min_x + geom_w * 0.5f) * s;
    const float org_y = cy - (box.min_y + geom_h * 0.5f) * s;
    brush_->SetColor(to_d2d(color));
    const float stroke_width = std::max(0.75f, stroke * s);
    for (const auto& poly : polys) {
      if (poly.size() < 2) continue;
      for (std::size_t i = 1; i < poly.size(); ++i) {
        target_->DrawLine(
            D2D1::Point2F(org_x + poly[i - 1].first * s, org_y + poly[i - 1].second * s),
            D2D1::Point2F(org_x + poly[i].first * s, org_y + poly[i].second * s), brush_,
            stroke_width);
      }
    }
  }

 private:
  bool make_layout(const std::string& utf8, FontRole font, ComPtr<IDWriteTextLayout>& out) {
    const auto idx = static_cast<std::size_t>(static_cast<int>(font));
    if (!resources_) return false;
    IDWriteTextFormat* format = idx < resources_->formats.size()
                                    ? resources_->formats[idx].Get()
                                    : resources_->formats[0].Get();
    if (!format) return false;
    const std::wstring text = to_wide(utf8);
    if (text.empty()) return false;
    return SUCCEEDED(resources_->dwrite_factory->CreateTextLayout(
        text.c_str(), static_cast<UINT32>(text.size()), format, FLT_MAX, FLT_MAX,
        out.GetAddressOf()));
  }

  SharedD2dResources* resources_ = nullptr;
  ID2D1DCRenderTarget* target_ = nullptr;
  ID2D1SolidColorBrush* brush_ = nullptr;
  bool drawing_ = false;
  bool valid_ = false;
};

}  // namespace

std::unique_ptr<Canvas> make_d2d_canvas(void* hdc, int width, int height, float scale) {
  return std::make_unique<D2dCanvas>(hdc, width, height, scale);
}

void discard_d2d_resources() { discard_shared_resources(); }

}  // namespace gui::render
