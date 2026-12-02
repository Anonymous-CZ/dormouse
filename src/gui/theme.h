// GUI 主题：Fluent 2 风格亮/暗双 Palette（色值照搬 Rust 版 theme.rs）。
// 动作身份色（休眠/睡眠/唤醒）全站一致；主题模式持久化到 config_store。
#pragma once

#include <cstdint>
#include <string>

namespace gui {

struct Color {
  uint8_t r = 0, g = 0, b = 0;
  uint8_t a = 255;

  constexpr Color() = default;
  constexpr Color(uint8_t rr, uint8_t gg, uint8_t bb, uint8_t aa = 255)
      : r(rr), g(gg), b(bb), a(aa) {}

  static constexpr Color from_hex(uint32_t rgb, uint8_t a = 255) {
    return Color(static_cast<uint8_t>(rgb >> 16),
                 static_cast<uint8_t>(rgb >> 8),
                 static_cast<uint8_t>(rgb), a);
  }
};

// 语义色调
enum class Tone { Accent, Success, Neutral, Caution, Danger };

// 主题模式
enum class ThemeMode { Light, Dark, System };

struct Palette {
  // 基底
  Color bg_mica;          // 窗口背景
  Color surface_card;     // 卡片
  Color layer;            // 层叠面板
  Color control;          // 控件底
  Color control_alt;      // 备选控件底
  Color control_hover;    // hover 叠加（白/黑半透明）
  Color control_press;    // 按下叠加
  Color stroke_card;      // 卡片描边
  Color stroke_control;   // 控件描边
  Color stroke_strong;    // 强描边
  // 文本
  Color text_primary;
  Color text_secondary;
  Color text_tertiary;
  Color text_disabled;
  Color text_on_accent;
  // 语义色
  Color accent;           // 主色
  Color accent_secondary;
  Color accent_tertiary;
  Color accent_subtle;    // 主色淡底
  Color success;
  Color success_soft;
  Color caution;
  Color caution_soft;
  Color danger;           // 危险前景
  Color danger_soft;
  Color danger_fill;      // 危险按钮底
  Color danger_fill_hover;

  // 声音锁的幅度条（浅绿 → 浅黄 → 浅红三档，中间按幅度插值）与门限红线、条的底色。
  // 深浅两套色值不同：「浅」是相对当前底色而言的，同一组色值不可能在 #2B2B2B 与 #FFFFFF
  // 上都保持「浅且可辨」——亮色下过浅会直接糊进卡片里。
  Color meter_low;
  Color meter_mid;
  Color meter_high;
  Color meter_track;
  Color limit_line;

  // 动作身份色（与色调无关，全站一致）——存 RGB 值，经 action_color() 转换
  static constexpr uint32_t kHibernateRGB = 0x60CDFF;
  static constexpr uint32_t kSleepRGB = 0x4EC9B0;
  static constexpr uint32_t kWakeRGB = 0xF0C000;

  static const Palette& dark();
  static const Palette& light();

  // 按 Tone 取前景色。
  Color tone_fg(Tone t) const;
  // 按 Tone 取淡底色。
  Color tone_soft(Tone t) const;
};

// 动作身份色统一入口。
const Color& action_color(int action_idx);  // 0=hibernate 1=sleep 2=wake

// 当前生效 Palette（由 window.cpp 依据 ThemeMode + 系统深浅维护）。
const Palette& current_palette();
bool current_is_dark();
void set_current_dark(bool dark);  // 供 window.cpp 主题切换调用

// 主题模式读写（持久化到 config_store 的 config.toml）。
ThemeMode load_theme_mode();
void save_theme_mode(ThemeMode mode);
const char* theme_mode_str(ThemeMode m);
ThemeMode theme_mode_parse(const std::string& s);

}  // namespace gui
