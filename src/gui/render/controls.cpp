#include "gui/render/controls.h"

#include <algorithm>
#include <cmath>

#include "gui/dpi.h"
#include "gui/icons.h"
#include "gui/slider_math.h"
#include "sound_lock_math.h"

namespace gui::render {

namespace {

CanvasRect cr(const RectF& r) {
  return CanvasRect(r.x, r.y, r.w, r.h);
}

Color brighten(const Color& c, int delta) {
  const auto up = [delta](uint8_t v) {
    return static_cast<uint8_t>(std::min(255, static_cast<int>(v) + delta));
  };
  return Color(up(c.r), up(c.g), up(c.b), c.a);
}

Color mix_color(const Color& a, const Color& b, float t) {
  const float k = std::clamp(t, 0.0f, 1.0f);
  const auto lerp = [k](uint8_t x, uint8_t y) {
    const float v = static_cast<float>(x) + (static_cast<float>(y) - static_cast<float>(x)) * k;
    return static_cast<uint8_t>(v + 0.5f);
  };
  return Color(lerp(a.r, b.r), lerp(a.g, b.g), lerp(a.b, b.b), lerp(a.a, b.a));
}

Color meter_fill_color(float percent) {
  const Palette& p = current_palette();
  const float stop = sound_lock_math::color_stop(percent);
  if (stop <= 1.0f) return mix_color(p.meter_low, p.meter_mid, stop);
  return mix_color(p.meter_mid, p.meter_high, stop - 1.0f);
}

}  // namespace

void draw_card(Canvas& canvas, const RectF& rect, float radius, bool hover) {
  const Palette& p = current_palette();
  canvas.fill_rounded_rect(cr(rect), p.surface_card, radius);
  if (hover) canvas.fill_rounded_rect(cr(rect), p.control_hover, radius);
  canvas.stroke_rounded_rect(cr(rect), p.stroke_card, radius, 1.0f);
}

void draw_button(Canvas& canvas, const Button& btn, BtnState state) {
  if (!btn.enabled) state = BtnState::Disabled;
  const Palette& p = current_palette();
  const bool dark = current_is_dark();
  const RectF r = btn.rect;

  Color fill;
  Color fg;
  Color stroke = p.stroke_control;

  const int step = (state == BtnState::Hover)   ? (dark ? 14 : 12)
                   : (state == BtnState::Press) ? (dark ? 26 : 22)
                                                : 0;
  const auto shade = [&](Color base) {
    if (step == 0) return base;
    const float t = static_cast<float>(step) / 100.0f;
    const int to = dark ? 255 : 0;
    const auto move = [&](uint8_t v) {
      const int src = static_cast<int>(v);
      return static_cast<uint8_t>(src + static_cast<int>((to - src) * t));
    };
    return Color(move(base.r), move(base.g), move(base.b), base.a);
  };

  switch (btn.style) {
    case BtnStyle::Accent:
      fill = p.accent;
      fg = p.text_on_accent;
      break;
    case BtnStyle::Standard:
      fill = p.control_alt;
      fg = p.text_primary;
      break;
    case BtnStyle::Subtle:
      fill = (state == BtnState::Hover) ? p.control_hover
             : (state == BtnState::Press) ? p.control_press
                                          : Color(0, 0, 0, 0);
      fg = p.text_primary;
      stroke = Color(0, 0, 0, 0);
      break;
    case BtnStyle::Danger:
      fill = (state == BtnState::Hover || state == BtnState::Press) ? p.danger_fill_hover
                                                                   : p.danger_fill;
      fg = Color(255, 255, 255);
      stroke = p.danger_fill;
      break;
  }
  if (btn.style == BtnStyle::Accent || btn.style == BtnStyle::Standard) {
    fill = shade(fill);
    if (btn.style == BtnStyle::Accent) stroke = fill;
  }
  if (state == BtnState::Disabled) {
    fill = p.control_alt;
    fg = p.text_disabled;
    stroke = p.stroke_control;
  }

  if (fill.a > 0) canvas.fill_rounded_rect(cr(r), fill, 4.0f);
  if (stroke.a > 0) canvas.stroke_rounded_rect(cr(r), stroke, 4.0f, 1.0f);

  const float text_w = canvas.measure_text(btn.text, FontRole::Body).width;
  constexpr float icon_size = 16.0f;
  const float gap = (btn.icon && !btn.text.empty()) ? 6.0f : 0.0f;
  const float total = (btn.icon ? icon_size : 0) + gap + text_w;
  float cx = r.x + (r.w - total) / 2.0f;
  const float cy = r.y + r.h / 2.0f;
  if (btn.icon) {
    canvas.draw_icon(btn.icon, cx + icon_size / 2.0f, cy, icon_size, fg);
    cx += icon_size + gap;
  }
  canvas.draw_text(btn.text, cx, r.y, FontRole::Body, fg, true, r.h);
}

void draw_chip(Canvas& canvas, const RectF& rect, const Chip& chip) {
  const Palette& p = current_palette();
  canvas.fill_rounded_rect(cr(rect), p.tone_soft(chip.tone), rect.h / 2.0f);
  float cx = rect.x + 10.0f;
  if (chip.dot) {
    canvas.fill_rounded_rect(cr(RectF(cx, rect.y + rect.h / 2.0f - 3.0f, 6.0f, 6.0f)),
                             p.tone_fg(chip.tone), 3.0f);
    cx += 10.0f;
  }
  canvas.draw_text(chip.text, cx, rect.y, FontRole::Small, p.tone_fg(chip.tone), true,
                   rect.h);
}

void draw_info_bar(Canvas& canvas, const InfoBar& bar) {
  const Palette& p = current_palette();
  const RectF r = bar.rect;
  canvas.fill_rounded_rect(cr(r), p.tone_soft(bar.tone), 4.0f);
  canvas.fill_rounded_rect(cr(RectF(r.x, r.y, 3.0f, r.h)), p.tone_fg(bar.tone), 1.5f);

  constexpr float icon_size = 18.0f;
  float cx = r.x + 14.0f;
  const float cy = r.y + r.h / 2.0f;
  const char* icon = icons::INFO;
  if (bar.tone == Tone::Caution) icon = icons::WARNING;
  if (bar.tone == Tone::Danger) icon = icons::ICON_ERROR;
  if (bar.tone == Tone::Success) icon = icons::CHECK;
  canvas.draw_icon(icon, cx + icon_size / 2.0f, cy, icon_size, p.tone_fg(bar.tone));
  cx += icon_size + 10.0f;

  if (bar.desc.empty()) {
    canvas.draw_text(bar.title, cx, r.y, FontRole::Body, p.text_primary, true, r.h);
  } else {
    canvas.draw_text(bar.title, cx, r.y + 8.0f, FontRole::Body, p.text_primary);
    canvas.draw_text(bar.desc, cx, r.y + 26.0f, FontRole::Small, p.text_secondary);
  }

  if (bar.closable) {
    if (bar.close_hover) {
      const float cxx = bar.close_rect.x + bar.close_rect.w / 2.0f;
      const float cyy = bar.close_rect.y + bar.close_rect.h / 2.0f;
      canvas.fill_rounded_rect(cr(RectF(cxx - 12.0f, cyy - 12.0f, 24.0f, 24.0f)),
                               p.control_hover, 4.0f);
    }
    canvas.draw_icon(icons::CLOSE, bar.close_rect.x + bar.close_rect.w / 2.0f,
                     r.y + r.h / 2.0f, 14.0f, p.text_tertiary);
  }
}

void draw_segmented(Canvas& canvas, const Segmented& seg) {
  const Palette& p = current_palette();
  canvas.fill_rounded_rect(cr(seg.rect), p.control_alt, 4.0f);
  const float n = static_cast<float>(seg.items.size());
  if (n <= 0.0f) return;
  const float seg_w = seg.rect.w / n;
  if (seg.hover >= 0 && seg.hover < static_cast<int>(seg.items.size()) &&
      seg.hover != seg.selected) {
    canvas.fill_rounded_rect(
        cr(RectF(seg.rect.x + seg.hover * seg_w, seg.rect.y, seg_w, seg.rect.h)),
        p.control_hover, 4.0f);
  }
  const RectF sel(seg.rect.x + seg.selected * seg_w, seg.rect.y, seg_w, seg.rect.h);
  canvas.fill_rounded_rect(cr(sel), p.surface_card, 4.0f);
  canvas.stroke_rounded_rect(cr(sel), p.stroke_control, 4.0f, 1.0f);
  for (std::size_t i = 0; i < seg.items.size(); ++i) {
    const Color& c = (static_cast<int>(i) == seg.selected) ? p.text_primary : p.text_secondary;
    const float tw = canvas.measure_text(seg.items[i], FontRole::Body).width;
    canvas.draw_text(seg.items[i], seg.rect.x + i * seg_w + (seg_w - tw) / 2.0f, seg.rect.y,
                     FontRole::Body, c, true, seg.rect.h);
  }
}

void draw_slider(Canvas& canvas, const Slider& s, BtnState state) {
  const Palette& p = current_palette();
  if (!s.enabled) state = BtnState::Disabled;
  const auto t = slider_math::track_geometry(s.rect.x, s.rect.y, s.rect.w, s.rect.h,
                                             kSliderTrackH, kSliderHandleSize);
  canvas.fill_rounded_rect(cr(RectF(t.x, t.y, t.w, t.h)), p.control_alt, t.h / 2.0f);

  const float ratio = slider_math::ratio_of(s.value, s.min, s.max);
  const float cx = slider_math::handle_center_x(t.x, t.w, ratio);
  const float cy = t.y + t.h / 2.0f;
  Color fill = s.enabled ? p.accent : p.text_disabled;
  if (state == BtnState::Hover) fill = brighten(fill, 24);
  else if (state == BtnState::Press) fill = brighten(fill, 40);

  if (cx > t.x) {
    canvas.fill_rounded_rect(cr(RectF(t.x, t.y, cx - t.x, t.h)), fill, t.h / 2.0f);
  }

  const float r = kSliderHandleSize / 2.0f;
  const RectF outer(cx - r, cy - r, kSliderHandleSize, kSliderHandleSize);
  const float stroke_w = (state == BtnState::Hover || state == BtnState::Press) ? 2.5f : 2.0f;
  canvas.fill_rounded_rect(cr(outer), s.enabled ? p.surface_card : p.control_alt, r);
  canvas.stroke_rounded_rect(cr(outer), fill, r, stroke_w);
  if (s.enabled) {
    const float dot = s.dragging ? 10.0f : 8.0f;
    canvas.fill_rounded_rect(cr(RectF(cx - dot / 2.0f, cy - dot / 2.0f, dot, dot)), fill,
                             dot / 2.0f);
  }
}

void draw_switch(Canvas& canvas, const Switch& sw, BtnState state) {
  const Palette& p = current_palette();
  if (!sw.enabled) state = BtnState::Disabled;
  RectF track = sw.rect;
  track.w = kSwitchTrackW;
  track.h = kSwitchTrackH;
  const float radius = track.h / 2.0f;
  Color track_fill = (sw.enabled && sw.on) ? p.accent : p.control_alt;
  if (state == BtnState::Hover) track_fill = brighten(track_fill, 24);
  else if (state == BtnState::Press) track_fill = brighten(track_fill, 40);
  canvas.fill_rounded_rect(cr(track), track_fill, radius);
  if (sw.enabled && !sw.on) {
    if (state == BtnState::Hover) {
      canvas.fill_rounded_rect(cr(track), p.control_hover, radius);
    } else if (state == BtnState::Press) {
      canvas.fill_rounded_rect(cr(track), p.control_press, radius);
    }
  }
  constexpr float kKnob = 16.0f;
  constexpr float kInset = 2.0f;
  const float knob_x = sw.on ? track.x + track.w - kInset - kKnob : track.x + kInset;
  const Color knob_fill = sw.enabled ? Color(255, 255, 255) : p.text_disabled;
  canvas.fill_rounded_rect(cr(RectF(knob_x, track.y + kInset, kKnob, kKnob)), knob_fill,
                           kKnob / 2.0f);
}

void draw_band_meter(Canvas& canvas, const BandMeter& meter) {
  const Palette& p = current_palette();
  const float line_w = meter.dragging ? sound_lock_math::kLimitLineW + 1.0f
                                      : sound_lock_math::kLimitLineW;
  for (int i = 0; i < kBandMeterCount; ++i) {
    const RectF bar = meter.bars[i];
    if (!(bar.w > 0.0f) || !(bar.h > 0.0f)) continue;
    const float radius = std::min(bar.h * 0.5f, 4.0f);
    canvas.fill_rounded_rect(cr(bar), p.meter_track, radius);
    if (meter.enabled) {
      float percent = meter.values[i];
      if (!(percent == percent)) percent = 0.0f;
      percent = std::clamp(percent, 0.0f, 100.0f);
      if (percent > 0.0f) {
        const float fill_w = std::max(1.0f, bar.w * percent / 100.0f);
        const float fill_radius = std::min(radius, fill_w * 0.5f);
        canvas.fill_rounded_rect(cr(RectF(bar.x, bar.y, fill_w, bar.h)),
                                 meter_fill_color(percent), fill_radius);
      }
    }
    const float line_x = sound_lock_math::limit_line_x(bar.x, bar.w, meter.limit_percent);
    const RectF line(line_x - line_w * 0.5f, bar.y - 3.0f, line_w, bar.h + 6.0f);
    canvas.fill_rounded_rect(cr(line), meter.enabled ? p.limit_line : p.text_disabled,
                             line_w * 0.5f);
  }
}

void draw_hline(Canvas& canvas, float x1, float x2, float y, const Color& color) {
  // 与 widgets.cpp 的 draw_hline 同一像素吸附规则：非整数缩放下保持 1px 发丝线清晰。
  const float s = dpi::scale();
  const float ys = (std::lround(y * s + 0.5f) - 0.5f) / s;
  canvas.draw_line(x1, ys, x2, ys, color, 1.0f);
}

void draw_rounded_stroke(Canvas& canvas, const RectF& rect, const Color& color, float radius,
                         float width) {
  canvas.stroke_rounded_rect(cr(rect), color, radius, width);
}

void fill_rounded_safe(Canvas& canvas, const RectF& rect, const Color& color, float radius) {
  // Canvas 的两个后端都在半径超过矩形尺寸时自动降级为矩形，这里直接复用圆角绘制。
  canvas.fill_rounded_rect(cr(rect), color, radius);
}

void fill_rect(Canvas& canvas, const RectF& rect, const Color& color) {
  canvas.fill_rect(cr(rect), color);
}

}  // namespace gui::render
