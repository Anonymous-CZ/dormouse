// Canvas 版基础控件：卡片 / 按钮 / 徽章 / InfoBar / 分段 / 滑块 / 开关。
//
// 这些函数是阶段 2 逐页迁移用的**后端无关**版本。当前 GDI+ 页面仍可直接调用
// widgets.cpp 的同名函数；迁移中的页面改为接收 FrameContext::canvas()，两边使用
// 同一套 Palette、尺寸常量和数值换算，避免 D2D 页面与 GDI 页面长得不一样。
#pragma once

#include "gui/render/canvas.h"
#include "gui/render/text_layout.h"
#include "gui/widgets.h"

namespace gui::render {

void draw_card(Canvas& canvas, const RectF& rect, float radius = 10.0f, bool hover = false);
void draw_button(Canvas& canvas, const Button& btn, BtnState state);
void draw_chip(Canvas& canvas, const RectF& rect, const Chip& chip);
void draw_info_bar(Canvas& canvas, const InfoBar& bar);
void draw_segmented(Canvas& canvas, const Segmented& seg);
void draw_slider(Canvas& canvas, const Slider& slider, BtnState state);
void draw_switch(Canvas& canvas, const Switch& sw, BtnState state);
void draw_band_meter(Canvas& canvas, const BandMeter& meter);
void draw_hline(Canvas& canvas, float x1, float x2, float y, const Color& color);
void draw_rounded_stroke(Canvas& canvas, const RectF& rect, const Color& color, float radius,
                         float width = 1.0f);
void fill_rounded_safe(Canvas& canvas, const RectF& rect, const Color& color, float radius);
void fill_rect(Canvas& canvas, const RectF& rect, const Color& color);

// 兼容页面里遗留的 int font 编号，内部转成 FontRole。迁移中的页面可以逐步换枚举。
inline void draw_text(Canvas& canvas, const std::string& text, float x, float y, int font,
                      const Color& color, bool vcenter_in = false, float line_h = 0) {
  canvas.draw_text(text, x, y, static_cast<FontRole>(font), color, vcenter_in, line_h);
}

inline float measure_text(Canvas& canvas, const std::string& text, int font) {
  return canvas.measure_text(text, static_cast<FontRole>(font)).width;
}

inline std::string ellipsize(Canvas& canvas, const std::string& text, int font, float max_w) {
  return ellipsize(canvas, text, static_cast<FontRole>(font), max_w);
}

inline std::vector<std::string> wrap_text(Canvas& canvas, const std::string& text, int font,
                                          float max_w, std::size_t max_lines) {
  return wrap_text(canvas, text, static_cast<FontRole>(font), max_w, max_lines);
}

}  // namespace gui::render
