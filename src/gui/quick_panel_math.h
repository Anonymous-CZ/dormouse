// 托盘右键快捷面板的尺寸与行布局纯函数。
//
// 刻意不 include <windows.h>、也不依赖 widgets.h 的 RectF：与 slider_math.h 同一约定，
// 面板绘制与它的单测共用这一份几何，改布局不会出现「画在一处、命中在另一处」。
// 面板高度由「屏数 + 是否有页脚文案 + 声音锁是否开启」唯一决定（行数封顶），因此数据回来时
// 行高与控件位置都不会跳。
#pragma once

#include <algorithm>

#include "sound_lock_math.h"  // 频段数（kBandCount）与门限红线的像素 ↔ 百分比换算

namespace gui {
namespace quick_panel_math {

// 面板逻辑尺寸（96-DPI 单位；物理像素由 GDI+ 世界变换统一缩放）。
inline constexpr float kPanelW = 340.0f;
inline constexpr float kPanelPad = 16.0f;
inline constexpr float kRowH = 32.0f;        // 单行控件高度（与主窗口控件高一致）
inline constexpr float kRowGap = 6.0f;       // 相邻亮度行之间
inline constexpr float kBlockGap = 14.0f;    // 区块之间
inline constexpr float kStatusH = 24.0f;     // 状态行（仅在确实有文案时才占位）
inline constexpr float kValueW = 44.0f;      // 右端读数列（"100%" 放得下）
inline constexpr float kNameW = 76.0f;       // 亮度行左侧屏名列
inline constexpr float kInnerGap = 8.0f;     // 行内元素间距
inline constexpr int kMaxBrightnessRows = 4; // 逐屏亮度行上限（超出折叠为计数提示）

// ── 声音锁区（面板版，比显示页窄得多）──
// 开关行常驻；开启后追加「三条频段行（低频 / 中频 / 高频，每行 标签 + 进度条 + 读数）+ 一行状态」。
// 整块排在**主音量滑块之后、屏幕亮度进度条之前**（用户明确要求：声音锁是音量的事，
// 应该紧跟着音量，而不是吊在最下面）；开关一开一关只会推动它下面的亮度行与电源行。
inline constexpr float kSoundLockGap = 8.0f;        // 开关行 → 第一条频段行
inline constexpr float kSoundLockBandRowH = 22.0f;  // 单条频段行（比 32 的滑块行矮，三条不至于太高）
inline constexpr float kSoundLockBandRowGap = 1.0f;
inline constexpr float kSoundLockBarH = 12.0f;      // 条粗细（行内垂直居中）
inline constexpr float kSoundLockNameW = 44.0f;     // 「低频」标签列
inline constexpr float kSoundLockValueW = 38.0f;    // 右端「45%」
inline constexpr float kSoundLockBarMaxW = 200.0f;  // 条最长这么宽
inline constexpr float kSoundLockBarHitPad = 6.0f;  // 门限拖动热区上下外扩
inline constexpr float kSoundLockStatusGap = 2.0f;
inline constexpr float kSoundLockLineH = 14.0f;     // 状态行（小号字 11px 的一行）
inline constexpr int kSoundLockBandCount = sound_lock_math::kBandCount;

inline constexpr float kSoundLockBandBlockH =
    static_cast<float>(kSoundLockBandCount) * kSoundLockBandRowH +
    static_cast<float>(kSoundLockBandCount - 1) * kSoundLockBandRowGap;
// 开启后多出来的高度：条块前的间距 + 三条频段行 + 状态行。
inline constexpr float kSoundLockExtraH =
    kSoundLockGap + kSoundLockBandBlockH + kSoundLockStatusGap + kSoundLockLineH;

// 逐屏亮度要画几行：0 块屏也要占一行（用来说明「未检测到显示器」），其余按屏数封顶。
// 行数只取决于屏数，所以数据抵达时不会把正在拖的滑块挪走。
inline int brightness_rows(int monitor_count) {
  if (monitor_count <= 1) return 1;
  return std::min(monitor_count, kMaxBrightnessRows);
}

struct Box {
  float x = 0, y = 0, w = 0, h = 0;
};

struct PanelMetrics {
  float width = kPanelW;
  float height = 0;
  float content_x = kPanelPad;
  float content_w = kPanelW - kPanelPad * 2.0f;
  int rows = 1;              // 逐屏亮度行数（见 brightness_rows）
  float title_y = 0;         // 标题行 + 「更多 ⋯」
  float volume_label_y = 0;  // 音量标签行：图标 + 「音量」 + 静音开关
  float volume_slider_y = 0; // 音量滑块行
  // ── 声音锁（排在音量之后、亮度之前）──
  bool with_sound_lock = false;  // 本次是否画三条频段行（开关行恒在）
  float sound_lock_y = 0;   // 开关行
  float meter_y = 0;        // 第一条频段行（with_sound_lock=false 时不占位）
  float meter_status_y = 0; // 限幅 / 降级状态
  float brightness_y = 0;    // 第一行亮度（第 i 行为 brightness_row_y(m, i)）
  float power_y = 0;         // 「息屏 / 退出软件」
  float status_y = 0;        // 就地提示行（with_status=false 时不占位，但仍给出该 y）
};

// 自上而下逐块累加，高度天然跟随行数。
//
// with_status：本次是否有**页脚**文案要画（只有需要整行的失败原因 / 屏数溢出提示会占位；
// 「读取中…」「已点亮显示器」这类瞬时提示画在标题行右侧，不占高度，见 quick_panel.cpp）。
// 面板是瞬态浮层，底部原先**恒留** kBlockGap + kStatusH + kPanelPad（单屏下 14 + 24 + 16 = 54
// 逻辑像素），于是没有文案时底部挂着一大块纯空白，看着像面板「没画完」。无文案时把状态行连同
// 它前面的区块间距一并收回，底部只剩常规内边距（单屏高度 278 → 240）。
//
// 关键不变量：with_status 只影响 height，**不影响任何控件的 y**。文案出现/消失时面板底边上下动，
// 而标题、开关、滑块、电源按钮纹丝不动 —— 否则用户正指向「退出软件」时目的地会跑。
// 渲染、窗口尺寸（quick_panel.cpp 的 sync_size/show）必须传入同一个 with_status，
// 否则会出现「布局想画状态行、窗口没那高度」而把文案裁掉（或反过来留出空白）。
inline PanelMetrics metrics(int monitor_count, bool with_status, bool with_sound_lock = false) {
  PanelMetrics m;
  m.rows = brightness_rows(monitor_count);
  m.with_sound_lock = with_sound_lock;

  float y = kPanelPad;
  m.title_y = y;
  y += kRowH + kBlockGap;
  m.volume_label_y = y;
  y += kRowH + kRowGap;
  m.volume_slider_y = y;
  y += kRowH + kBlockGap;
  // 声音锁紧跟在音量之后（用户明确要求）：开关行常驻，开启后再追加条 + 读数 + 状态。
  m.sound_lock_y = y;
  y += kRowH;
  if (with_sound_lock) {
    m.meter_y = y + kSoundLockGap;
    m.meter_status_y = m.meter_y + kSoundLockBandBlockH + kSoundLockStatusGap;
    y = m.meter_status_y + kSoundLockLineH;
  } else {
    m.meter_y = 0.0f;
    m.meter_status_y = 0.0f;
  }
  y += kBlockGap;
  m.brightness_y = y;
  y += static_cast<float>(m.rows) * kRowH +
       static_cast<float>(m.rows - 1) * kRowGap + kBlockGap;
  m.power_y = y;
  y += kRowH;
  m.status_y = y + kBlockGap;
  if (with_status) {
    y = m.status_y + kStatusH;
  }
  y += kPanelPad;
  m.height = y;
  return m;
}

// 声音锁开关行的可点区：「文案 + 开关」整块（与音量行的静音开关同一约定）。
inline Box sound_lock_switch(const PanelMetrics& m, float switch_w, float switch_h) {
  return Box{m.content_x + m.content_w - switch_w,
             m.sound_lock_y + (kRowH - switch_h) * 0.5f, switch_w, switch_h};
}

// 一条频段行：左侧频段名 + 中间进度条 + 右端读数（与显示页 / 软件音量行同一套三段几何）。
struct SoundLockBandRow {
  Box label;
  Box bar;
  Box value;
};

// 三条频段行 + 门限拖动的几何。三行的条 x/w **完全相同** → 三条红线天然对齐成一列，
// 拖任意一行都按同一把尺换算（不需要「按下时冻结哪一条」那套）。
struct SoundLockBoxes {
  SoundLockBandRow rows[kSoundLockBandCount];
  Box bar;        // 三条共用的条矩形
  Box group;      // 整个频段块（含标签与读数）
  Box limit_hit;  // 拖动热区
};

inline SoundLockBoxes sound_lock_boxes(const PanelMetrics& m) {
  SoundLockBoxes boxes;
  const float bar_x = m.content_x + kSoundLockNameW + kInnerGap;
  const float avail = m.content_w - kSoundLockNameW - kInnerGap * 2.0f - kSoundLockValueW;
  const float bar_w = std::clamp(avail, 0.0f, kSoundLockBarMaxW);
  for (int i = 0; i < kSoundLockBandCount; ++i) {
    const float row_y = m.meter_y + static_cast<float>(i) * (kSoundLockBandRowH +
                                                            kSoundLockBandRowGap);
    SoundLockBandRow& row = boxes.rows[i];
    row.label = Box{m.content_x, row_y, kSoundLockNameW, kSoundLockBandRowH};
    row.bar = Box{bar_x, row_y + (kSoundLockBandRowH - kSoundLockBarH) * 0.5f, bar_w,
                  kSoundLockBarH};
    row.value = Box{bar_x + bar_w + kInnerGap, row_y, kSoundLockValueW, kSoundLockBandRowH};
  }
  boxes.bar = boxes.rows[0].bar;
  boxes.group = Box{m.content_x, m.meter_y, m.content_w, kSoundLockBandBlockH};
  boxes.limit_hit = Box{boxes.bar.x, boxes.bar.y - kSoundLockBarHitPad, boxes.bar.w,
                        kSoundLockBandBlockH + kSoundLockBarHitPad * 2.0f};
  return boxes;
}

inline float brightness_row_y(const PanelMetrics& m, int row) {
  return m.brightness_y + static_cast<float>(row) * (kRowH + kRowGap);
}

// 滑块行的三段几何：可选的左侧标签列 + 滑块整行热区 + 右端读数。
// 热区刻意取「整行」而不是细轨（与显示页同一约定）：细轨既难点中也不好按住拖动。
struct SliderRow {
  Box label;   // 屏名列；with_name=false 时 w == 0
  Box slider;  // 滑块整行热区
  Box value;   // 右端读数
};

inline SliderRow slider_row(const PanelMetrics& m, float y, bool with_name) {
  SliderRow r;
  r.value = Box{m.content_x + m.content_w - kValueW, y, kValueW, kRowH};

  float slider_x = m.content_x;
  if (with_name) {
    r.label = Box{m.content_x, y, kNameW, kRowH};
    slider_x = m.content_x + kNameW + kInnerGap;
  }
  const float slider_w = r.value.x - kInnerGap - slider_x;
  r.slider = Box{slider_x, y, std::max(0.0f, slider_w), kRowH};
  return r;
}

// 标题行右端的「更多 ⋯」按钮。
inline Box more_button(const PanelMetrics& m, float button_w) {
  return Box{m.content_x + m.content_w - button_w, m.title_y, button_w, kRowH};
}

// 音量标签行右端的静音开关（在行内垂直居中）。开关左侧的文字由调用方按字体宽度排，
// 命中区是「文字 + 开关」整块 —— 鼠标移到文字上点下去也应当生效。
inline Box mute_switch(const PanelMetrics& m, float switch_w, float switch_h) {
  return Box{m.content_x + m.content_w - switch_w,
             m.volume_label_y + (kRowH - switch_h) * 0.5f, switch_w, switch_h};
}

// 电源行的三格等宽按钮（0 = 息屏 / 1 = 截图 / 2 = 退出软件）。
// 3.23.0 从两格变三格：截图是面板上真正高频的动作，和「息屏 / 退出」同属「一次性动作」，
// 混进下面那排滑块里反而难找。三格在最小面板宽度下仍有 ~80px，放得下两个字 + 图标。
inline constexpr int kPowerButtonCount = 3;

inline Box power_button(const PanelMetrics& m, int index) {
  constexpr float kBtnGap = 12.0f;
  const float w = (m.content_w - kBtnGap * (kPowerButtonCount - 1)) /
                  static_cast<float>(kPowerButtonCount);
  return Box{m.content_x + static_cast<float>(index) * (w + kBtnGap), m.power_y, w, kRowH};
}

}  // namespace quick_panel_math
}  // namespace gui
