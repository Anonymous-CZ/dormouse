// Palette 实现：色值与 Rust 版 theme.rs 逐项对齐。
#include "gui/theme.h"

#include <string>

#include "config_store.h"

namespace gui {

// ───────────────────────── 暗色 ─────────────────────────
static const Palette kDark = []() {
  Palette p;
  p.bg_mica = Color::from_hex(0x202020);
  p.surface_card = Color::from_hex(0x2B2B2B);
  p.layer = Color::from_hex(0x292929);
  p.control = Color::from_hex(0x1F1F1F);
  p.control_alt = Color::from_hex(0x333333);
  p.control_hover = Color(255, 255, 255, 15);
  p.control_press = Color(255, 255, 255, 26);
  p.stroke_card = Color::from_hex(0x3D3D3D);
  p.stroke_control = Color::from_hex(0x333333);
  p.stroke_strong = Color::from_hex(0x4A4A4A);
  p.text_primary = Color::from_hex(0xFFFFFF);
  p.text_secondary = Color::from_hex(0xC5C5C5);
  p.text_tertiary = Color::from_hex(0x9D9D9D);
  p.text_disabled = Color::from_hex(0x5D5D5D);
  p.text_on_accent = Color::from_hex(0x1B1B1F);
  p.accent = Color::from_hex(0x60CDFF);
  p.accent_secondary = Color::from_hex(0x0093F9);
  p.accent_tertiary = Color::from_hex(0x0078D4);
  p.accent_subtle = Color(96, 205, 255, 31);
  p.success = Color::from_hex(0x6CCB5F);
  p.success_soft = Color(108, 203, 95, 36);
  p.caution = Color::from_hex(0xF0C000);
  p.caution_soft = Color(240, 192, 0, 36);
  p.danger = Color::from_hex(0xFF99A4);
  p.danger_soft = Color(255, 153, 164, 36);
  p.danger_fill = Color::from_hex(0xC42B1C);
  p.danger_fill_hover = Color::from_hex(0xA52618);
  // 声音锁幅度条：暗色底上「浅」= 高亮度低饱和，三档一眼可辨且不刺眼。
  p.meter_low = Color::from_hex(0xA6E3A1);
  p.meter_mid = Color::from_hex(0xF2E28B);
  p.meter_high = Color::from_hex(0xFF9B9B);
  p.meter_track = Color::from_hex(0x333333);
  p.limit_line = Color::from_hex(0xFF5A5A);
  return p;
}();

// ───────────────────────── 亮色 ─────────────────────────

static const Palette kLight = []() {
  Palette p;
  p.bg_mica = Color::from_hex(0xF3F3F3);
  p.surface_card = Color::from_hex(0xFFFFFF);
  p.layer = Color::from_hex(0xFAFAFA);
  p.control = Color::from_hex(0xFBFBFB);
  p.control_alt = Color::from_hex(0xF0F0F0);
  p.control_hover = Color(0, 0, 0, 10);
  p.control_press = Color(0, 0, 0, 18);
  p.stroke_card = Color::from_hex(0xE5E5E5);
  p.stroke_control = Color::from_hex(0xD6D6D6);
  p.stroke_strong = Color::from_hex(0xBFBFBF);
  p.text_primary = Color::from_hex(0x1A1A1A);
  p.text_secondary = Color::from_hex(0x4C4C4C);
  p.text_tertiary = Color::from_hex(0x757575);
  p.text_disabled = Color::from_hex(0xA6A6A6);
  p.text_on_accent = Color::from_hex(0xFFFFFF);
  p.accent = Color::from_hex(0x0078D4);
  p.accent_secondary = Color::from_hex(0x0067C0);
  p.accent_tertiary = Color::from_hex(0x005BA1);
  p.accent_subtle = Color(0, 120, 212, 26);
  p.success = Color::from_hex(0x0F7B0F);
  p.success_soft = Color(15, 123, 15, 26);
  p.caution = Color::from_hex(0x9D5D00);
  p.caution_soft = Color(157, 93, 0, 26);
  p.danger = Color::from_hex(0xC42B1C);
  p.danger_soft = Color(196, 43, 28, 26);
  p.danger_fill = Color::from_hex(0xC42B1C);
  p.danger_fill_hover = Color::from_hex(0xA52618);
  // 亮色底上「浅」需要往深走一档，否则三档会一起糊在白色卡片里分不出高低。
  p.meter_low = Color::from_hex(0x7CC47A);
  p.meter_mid = Color::from_hex(0xD9B93F);
  p.meter_high = Color::from_hex(0xE07A7A);
  p.meter_track = Color::from_hex(0xE8E8E8);
  p.limit_line = Color::from_hex(0xD13438);
  return p;
}();

const Palette& Palette::dark() { return kDark; }
const Palette& Palette::light() { return kLight; }

Color Palette::tone_fg(Tone t) const {
  switch (t) {
    case Tone::Accent: return accent;
    case Tone::Success: return success;
    case Tone::Neutral: return text_secondary;
    case Tone::Caution: return caution;
    case Tone::Danger: return danger;
  }
  return text_secondary;
}

Color Palette::tone_soft(Tone t) const {
  switch (t) {
    case Tone::Accent: return accent_subtle;
    case Tone::Success: return success_soft;
    case Tone::Neutral: return control_alt;
    case Tone::Caution: return caution_soft;
    case Tone::Danger: return danger_soft;
  }
  return control_alt;
}

const Color& action_color(int action_idx) {
  static const Color kActions[3] = {
      Color::from_hex(Palette::kHibernateRGB),
      Color::from_hex(Palette::kSleepRGB),
      Color::from_hex(Palette::kWakeRGB)};
  return kActions[action_idx < 0 || action_idx > 2 ? 0 : action_idx];
}

// ───────────────────────── 当前主题 ─────────────────────────

namespace {
bool g_dark = true;
}

const Palette& current_palette() { return g_dark ? kDark : kLight; }
bool current_is_dark() { return g_dark; }

void set_current_dark(bool dark) { g_dark = dark; }

ThemeMode load_theme_mode() {
  auto s = config_store::load_settings();
  auto it = s.find("themeMode");
  if (it == s.end() || !it->is_string()) return ThemeMode::System;
  const std::string& v = *it;
  if (v == "light") return ThemeMode::Light;
  if (v == "dark") return ThemeMode::Dark;
  return ThemeMode::System;
}

void save_theme_mode(ThemeMode mode) {
  auto s = config_store::load_settings();
  s["themeMode"] = theme_mode_str(mode);
  config_store::save_settings(s);
}

const char* theme_mode_str(ThemeMode m) {
  switch (m) {
    case ThemeMode::Light: return "light";
    case ThemeMode::Dark: return "dark";
    case ThemeMode::System: return "system";
  }
  return "system";
}

ThemeMode theme_mode_parse(const std::string& s) {
  if (s == "light") return ThemeMode::Light;
  if (s == "dark") return ThemeMode::Dark;
  return ThemeMode::System;
}

}  // namespace gui
