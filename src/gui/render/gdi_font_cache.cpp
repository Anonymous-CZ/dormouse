#include "gui/render/gdi_font_cache.h"

#include <objbase.h>
#include <windows.h>
#include <gdiplus.h>

#include <vector>

#include "gui/render/font_spec.h"

namespace gui::render {

namespace {

std::vector<Gdiplus::Font*>& font_cache() {
  static std::vector<Gdiplus::Font*> cache(static_cast<std::size_t>(FontRole::Count), nullptr);
  return cache;
}

}  // namespace

Gdiplus::Font* cached_gdi_font(int font) {
  auto& cache = font_cache();
  if (font < 0 || font >= static_cast<int>(cache.size())) font = 0;
  if (!cache[font]) {
    const FontSpec spec = font_spec(font);
    cache[font] = new Gdiplus::Font(
        spec.family, spec.size,
        spec.bold ? Gdiplus::FontStyleBold : Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
  }
  return cache[font];
}

void reset_gdi_font_cache() {
  for (auto*& f : font_cache()) {
    delete f;
    f = nullptr;
  }
}

}  // namespace gui::render
