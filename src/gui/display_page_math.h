// 显示与音量页的尺寸、行布局与行状态纯逻辑。
//
// 刻意不 include <windows.h>、不依赖 widgets.h 的 RectF 与任何 GDI+ 类型：
// 与 quick_panel_math.h / slider_math.h 同一约定 —— 绘制与它的单测共用这一份几何，
// 改布局不会出现「画在一处、命中在另一处」。
//
// 本页有两块可变的列表：
//   1) 软件音量（展开后每个正在发声的程序一行）；
//   2) 逐屏亮度（每块屏一行），以及它下面可展开的「屏幕信息」字段块（3.18.0）。
// 两者的行数都只由数据条数决定，因此高度天然跟随数据：卡片高度、行 y、命中矩形
// 全部由这里的纯函数给出，绘制与 WM_LBUTTONDOWN 的拖拽换算不会各算一套。
#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "display.h"
#include "gui/display_intent.h"
#include "gui/idle_watch_math.h"
#include "sound_lock_math.h"  // 频段数（kBandCount）与门限红线的像素 ↔ 百分比换算
#include "volume.h"

namespace gui {
namespace display_page_math {

// ───────────────────────── 尺寸常量（逻辑单位，与其它页面同源） ─────────────────────────

inline constexpr float kCardPad = 16.0f;    // 卡片内边距（与改版前一致）
inline constexpr float kRowH = 32.0f;       // 单行控件高度（与主窗口其它控件一致）
inline constexpr float kRowGap = 6.0f;      // 相邻滑块行之间
inline constexpr float kBlockGap = 12.0f;   // 区块之间（主音量 → 软件音量列表）
inline constexpr float kHintLineH = 20.0f;  // 占位/提示行（空态、溢出计数）
inline constexpr float kValueW = 48.0f;     // 右端读数列（"100%" 放得下）
inline constexpr float kInnerGap = 8.0f;    // 行内元素间距
inline constexpr float kNameW = 132.0f;     // 软件名 / 屏名列（超长由 ellipsize 截断）
// 会话行的静音开关与 widgets.h 的 kSwitchTrackW/H 同值（这里不 include widgets.h，
// 否则会把 GDI+ / windows.h 拖进纯逻辑头，单测就没法独立链接了）。
inline constexpr float kSwitchW = 40.0f;
inline constexpr float kSwitchH = 20.0f;
inline constexpr int kMaxSessionRows = 8;     // 软件音量行上限（超出折叠为计数提示）
inline constexpr int kMaxBrightnessRows = 8;  // 逐屏亮度行上限（超出折叠为计数提示）

struct Box {
  float x = 0, y = 0, w = 0, h = 0;
};

// 行数封顶。负数（数据异常）按 0 处理，避免把负行数传进高度累加。
inline int session_rows(int count) { return std::min(std::max(count, 0), kMaxSessionRows); }
inline int brightness_rows(int monitor_count) {
  return std::min(std::max(monitor_count, 0), kMaxBrightnessRows);
}

// ───────────────────────── 音量卡片（主音量 + 声音锁 + 可展开的软件音量） ─────────────────────────

// 主音量区（标题行 + 主音量滑块 + 说明行）的底部 y 与改版前逐像素一致（104）。
// 注意它现在只是「主音量区」的底，不再是整张卡片的收起高度 —— 下面还有一行常驻的
// 声音锁开关（开关必须一直可见，否则用户根本找不到这个功能）。
inline constexpr float kVolumeCardClosedH = 104.0f;

// ── 声音锁区（开关行常驻；三条频段行 / 状态行仅在开启时出现）──
//
// 高度刻意是**常数**、且与数据无关：幅度条每 50ms 就有新数据，如果高度或 y 由数据决定，
// 用户正拖着那条红色门限线时它就会被挪走（显示页历史上被反复投诉的「拖到一半行换人」）。
inline constexpr float kSoundLockRowY = kVolumeCardClosedH + 4.0f;  // 开关行（与说明行留 4px 呼吸）
inline constexpr float kSoundLockRowH = kRowH;
inline constexpr float kSoundLockBarGap = 6.0f;      // 开关行 → 第一条频段行
// 三条频段行：每行都是「标签 + 进度条 + 读数」，自上而下低频 / 中频 / 高频。
// 三行的条 x/w **完全相同**，因此三条红线天然对齐成一列 —— 「贯穿三条的一条竖线」。
inline constexpr float kSoundLockBandRowH = 26.0f;    // 单行高度（比 32 的滑块行略矮）
inline constexpr float kSoundLockBandRowGap = 2.0f;
inline constexpr float kSoundLockBarH = 14.0f;        // 条粗细（在行内垂直居中）
inline constexpr float kSoundLockNameW = 48.0f;       // 「低频」标签列
inline constexpr float kSoundLockValueW = 44.0f;      // 右端「45%」
inline constexpr float kSoundLockBarMaxW = 380.0f;    // 条最长这么宽（铺满整卡就不像"窄进度条"了）
inline constexpr float kSoundLockBarHitPad = 6.0f;    // 门限拖动热区上下外扩
inline constexpr float kSoundLockHintGap = 6.0f;
inline constexpr float kSoundLockHintH = 18.0f;       // 限幅状态 / 降级提示（恒占位，不跳版）
inline constexpr int kSoundLockBandCount = sound_lock_math::kBandCount;

// ── 响应速度（3.15.2）──
//
// 「压低快慢」过去是写死在音频线程里的常量（见 sound_lock_math.h 的响应速度档位），
// 用户只能忍受；现在是一行档位选择（灵敏 / 标准 / 舒缓 / 自定义），选「自定义」时其下
// 再展开两条滑块（压低响应 / 恢复速度）。
//
// 位置刻意排在**三条频段行与状态行之下**：档位行与自定义块的 y 因此与门限红线无关 ——
// 切档位、展开自定义都不会让正在拖的红线跳走（同「高度与 y 不随实时数据变化」的理由）。
inline constexpr float kSoundLockSpeedGap = 8.0f;      // 状态行 → 档位行
inline constexpr float kSoundLockSpeedRowH = kRowH;    // 档位行 / 自定义滑块行行高
// 名称列宽：要同时放下「响应速度」「压低响应」「恢复速度」与 3.15.3 的「峰值灵敏度」
//（5 个字 × 13px ≈ 65px）。整块共用一列宽是刻意的 —— 两行分段控件的左缘因此对齐成一列，
// 不会出现「上面一行缩进一点、下面一行顶出去」的错位观感。
inline constexpr float kSoundLockSpeedLabelW = 80.0f;
inline constexpr float kSoundLockSpeedCellW = 78.0f;   // 分段控件每格宽（「自定义」三个字放得下）
inline constexpr int kSoundLockSpeedCells = sound_lock_math::kResponsePresetCount;
inline constexpr float kSoundLockSpeedSegW =
    kSoundLockSpeedCellW * static_cast<float>(kSoundLockSpeedCells);
// 自定义滑块的读数列：「2000 ms」比通用的「100%」长，48 的通用值会挤掉数字。
inline constexpr float kSoundLockCustomValueW = 64.0f;
inline constexpr float kSoundLockCustomGap = kRowGap;  // 档位行 → 第一条自定义滑块行

// ── 峰值灵敏度（3.15.3）──
//
// 位置：排在**整个响应速度块之后**（含自定义档展开的两条滑块）。用户的原始要求是
// 「放在响应速度行之下」，而两条自定义滑块在语义上从属于「响应速度」档位 —— 把新行插进
// 档位行与滑块之间会把「哪个滑块属于哪个档位」割裂开（自定义未展开时两种排法视觉上一致）。
// 与响应速度一样：新行只向下生长，切档位不会挪动三条频段行与门限红线。
inline constexpr float kSoundLockPeakGap = 8.0f;       // 响应速度块 → 峰值灵敏度行
inline constexpr float kSoundLockPeakRowH = kRowH;
inline constexpr int kSoundLockPeakCells = sound_lock_math::kPeakSenseCount;
// 与响应速度的分段控件同宽（同格宽 × 同格数）：两行左缘、格宽、右缘全部对齐。
inline constexpr float kSoundLockPeakSegW =
    kSoundLockSpeedCellW * static_cast<float>(kSoundLockPeakCells);
// 代价提示：常驻一行小字、**恒占位不跳版**（同状态行的 kSoundLockHintH 约定）。
// 开启峰值灵敏度会改变听感（瞬态 / 鼓点类更常被压低）并带来一点 CPU 开销，必须让用户在
// 点之前就看得到 —— 藏在文档或 tooltip 里等于没说。
inline constexpr float kSoundLockPeakHintGap = 4.0f;
inline constexpr float kSoundLockPeakHintH = kSoundLockHintH;

// 三条频段行的总高（自上而下等距排列）。
inline constexpr float kSoundLockBandBlockH =
    static_cast<float>(kSoundLockBandCount) * kSoundLockBandRowH +
    static_cast<float>(kSoundLockBandCount - 1) * kSoundLockBandRowGap;

// 声音锁「开启后多出来」的高度，拆成四块，便于「自定义展开只加一块」的算术自证：
//   幅度条块（三条 + 状态行） + 档位行块 + 峰值灵敏度块（档位行 + 代价提示） + 自定义块（仅自定义档）。
inline constexpr float kSoundLockMeterBlockH =
    kSoundLockBarGap + kSoundLockBandBlockH + kSoundLockHintGap + kSoundLockHintH;
inline constexpr float kSoundLockSpeedBlockH = kSoundLockSpeedGap + kSoundLockSpeedRowH;
inline constexpr float kSoundLockCustomBlockH =
    kSoundLockCustomGap + 2.0f * kSoundLockSpeedRowH + kRowGap;  // 两条滑块 + 行间距
inline constexpr float kSoundLockPeakBlockH =
    kSoundLockPeakGap + kSoundLockPeakRowH + kSoundLockPeakHintGap + kSoundLockPeakHintH;
inline constexpr float kSoundLockExtraH =
    kSoundLockMeterBlockH + kSoundLockSpeedBlockH + kSoundLockPeakBlockH;

// 开启声音锁后多出来的高度（custom_open = 自定义档展开两条滑块）。
inline float sound_lock_extra_h(bool custom_open) {
  return kSoundLockExtraH + (custom_open ? kSoundLockCustomBlockH : 0.0f);
}

struct VolumeCardMetrics {
  float height = kVolumeCardClosedH;
  float header_y = 10.0f;  // 标题行：卡片名 + 静音按钮 + 展开/收起按钮
  float slider_y = 50.0f;  // 主音量滑块行
  float hint_y = 86.0f;    // 主音量说明行
  // ── 声音锁 ──
  bool lock_on = false;        // 本次是否开启（决定三条频段行 / 状态行 / 档位行是否存在）
  float lock_y = kSoundLockRowY;  // 开关行（常驻）
  float band_y = 0.0f;         // 第一条频段行（未开启时为 0，不参与绘制）
  float lock_hint_y = 0.0f;
  // 档位行与自定义块（未开启时同样为 0）。custom_open 只由用户选的档位决定，
  // 与实时电平无关 —— 和 band_y 一样是「不许随数据跳版」的字段。
  bool custom_open = false;
  float speed_y = 0.0f;    // 「响应速度」档位行
  float custom_y = 0.0f;   // 自定义块的第一条滑块行
  // 峰值灵敏度档位行 + 其下方的代价提示行（3.15.3，同样恒为常数，不随数据跳版）。
  float peak_y = 0.0f;
  float peak_hint_y = 0.0f;
  float list_y = 0.0f;     // 第一条软件音量行（未展开时无意义）
  int rows = 0;            // 画出的软件音量行数
  int overflow = 0;        // 因超出上限被折叠的会话数
};

// 卡片「固定部分」的底部 y（不含底内边距、不含可展开的软件音量列表）。
inline float volume_fixed_bottom(bool sound_lock_on, bool custom_open = false) {
  return kSoundLockRowY + kSoundLockRowH +
         (sound_lock_on ? sound_lock_extra_h(custom_open) : 0.0f);
}

// expanded：是否展开软件音量列表；session_count：本次真值的会话条数；
// sound_lock_on：声音锁是否开启（只影响高度与几个 y，**不影响任何已有控件的 y**）；
// custom_open：响应速度是否选在「自定义」档（同上，只往下长）。
// rows/overflow 只由 session_count 决定，数据到达时不会把正在拖的那一行挪走。
inline VolumeCardMetrics volume_card(bool expanded, int session_count, bool sound_lock_on = false,
                                     bool custom_open = false) {
  VolumeCardMetrics m;
  m.lock_on = sound_lock_on;
  if (sound_lock_on) {
    m.band_y = kSoundLockRowY + kSoundLockRowH + kSoundLockBarGap;
    m.lock_hint_y = m.band_y + kSoundLockBandBlockH + kSoundLockHintGap;
    m.speed_y = m.lock_hint_y + kSoundLockHintH + kSoundLockSpeedGap;
    m.custom_open = custom_open;
    if (custom_open) m.custom_y = m.speed_y + kSoundLockSpeedRowH + kSoundLockCustomGap;
    // 峰值灵敏度排在**整个响应速度块之后**（理由见 kSoundLockPeakGap 的注释）：
    // 自定义档展开时它让到两条滑块之下，未展开时紧跟在档位行之下。
    const float speed_bottom = m.speed_y + kSoundLockSpeedRowH;
    const float custom_bottom =
        custom_open ? speed_bottom + kSoundLockCustomBlockH : speed_bottom;
    m.peak_y = custom_bottom + kSoundLockPeakGap;
    m.peak_hint_y = m.peak_y + kSoundLockPeakRowH + kSoundLockPeakHintGap;
  }
  m.height = volume_fixed_bottom(sound_lock_on, custom_open) + kCardPad;
  if (!expanded) return m;

  const int count = std::max(session_count, 0);
  m.rows = session_rows(count);
  m.overflow = count - m.rows;
  m.list_y = volume_fixed_bottom(sound_lock_on, custom_open) + kBlockGap;

  float bottom = m.list_y;
  if (m.rows > 0) {
    bottom += static_cast<float>(m.rows) * kRowH + static_cast<float>(m.rows - 1) * kRowGap;
  } else {
    bottom += kHintLineH;  // 空态：「当前没有正在播放声音的程序」
  }
  if (m.overflow > 0) bottom += kRowGap + kHintLineH;  // 溢出计数行
  m.height = bottom + kCardPad;
  return m;
}

inline float volume_session_row_y(const VolumeCardMetrics& m, int row) {
  return m.list_y + static_cast<float>(row) * (kRowH + kRowGap);
}

// ───────────────────────── 声音锁区几何 ─────────────────────────

// 一条频段行：左侧频段名 + 中间进度条 + 右端读数（与软件音量行同一套三段几何）。
struct SoundLockBandRow {
  Box label;  // 「低频」标签列
  Box bar;    // 进度条（三条的 x/w 完全相同）
  Box value;  // 右端读数（「45%」）
};

// 单条频段行（x/w 为内容区；y 为**绝对** y）。
// 条的宽度取「内容宽 − 标签 − 读数」，但**封顶** kSoundLockBarMaxW：窗口拉宽时条不该跟着
// 拉成一条几乎无起伏的长线（读数的可读性反而变差），窄一点的条更像电平表。
inline SoundLockBandRow sound_lock_band_row(float x, float w, float y) {
  SoundLockBandRow r;
  r.label = Box{x, y, kSoundLockNameW, kSoundLockBandRowH};
  const float bar_x = x + kSoundLockNameW + kInnerGap;
  const float avail = w - kSoundLockNameW - kInnerGap * 2.0f - kSoundLockValueW;
  const float bar_w = std::clamp(avail, 0.0f, kSoundLockBarMaxW);
  r.bar = Box{bar_x, y + (kSoundLockBandRowH - kSoundLockBarH) * 0.5f, bar_w, kSoundLockBarH};
  r.value = Box{bar_x + bar_w + kInnerGap, y, kSoundLockValueW, kSoundLockBandRowH};
  return r;
}

// 自定义档的一条滑块行：名称列 + 滑块整行热区 + 右端读数（「8 ms」/「800 ms」）。
// 与通用 slider_row 的分工：那一个的 kNameW(132) / kValueW(48) 是给软件名与「100%」的，
// 用在这里会让滑块无谓右移 80 多像素、读数又放不下「2000 ms」，因此名称列与读数列各给
// 一份更贴合的宽度。几何形状（名称 → 滑块 → 读数、热区取整行）与通用行一致。
struct SoundLockSpeedSliderRow {
  Box label;
  Box slider;
  Box value;
};

inline SoundLockSpeedSliderRow sound_lock_custom_row(float x, float w, float y) {
  SoundLockSpeedSliderRow r;
  r.label = Box{x, y, kSoundLockSpeedLabelW, kSoundLockSpeedRowH};
  const float slider_x = x + kSoundLockSpeedLabelW + kInnerGap;
  r.value = Box{x + w - kSoundLockCustomValueW, y, kSoundLockCustomValueW, kSoundLockSpeedRowH};
  // 卡片过窄时宽度钳到 0（负数会被滑块绘制当成反向轨道）。
  r.slider = Box{slider_x, y, std::max(0.0f, r.value.x - kInnerGap - slider_x),
                 kSoundLockSpeedRowH};
  return r;
}

// 声音锁区的三条频段行 + 门限拖动 + 响应速度档位行/自定义滑块的几何。
struct SoundLockLayout {
  SoundLockBandRow rows[kSoundLockBandCount];  // 自上而下：低频 / 中频 / 高频
  Box bar;        // 三条共用的条矩形（三条 x/w 相同 → 红线天然对齐成一列）
  Box limit_hit;  // 门限拖动热区（三条条所在的一列，上下各外扩一点）
  // ── 响应速度（3.15.2，全部在门限红线之下，改档位不会挪动 above 的任何东西）──
  Box speed_label;                         // 「响应速度」
  Box speed_seg;                           // 分段控件整块（四格）
  Box speed_cells[kSoundLockSpeedCells];   // 每格命中（与绘制同源：一格一个命令）
  bool custom_open = false;                // 自定义档是否展开
  SoundLockSpeedSliderRow custom[2];       // 0 = 压低响应，1 = 恢复速度；未展开时全 0
  // ── 峰值灵敏度（3.15.3，同样全部在门限红线之下）──
  Box peak_label;                          // 「峰值灵敏度」
  Box peak_seg;                            // 分段控件整块（四格，与响应速度等宽、左缘对齐）
  Box peak_cells[kSoundLockPeakCells];     // 每格命中（与绘制同源：一格一个命令）
  Box peak_hint;                           // 代价提示小字（常驻，恒占位）
};

// card_y 是卡片顶边的**绝对** y（页面可滚动，VolumeCardMetrics 里的 y 都是卡片内相对值）。
// 必须传进来：少了它，条会被画到页面坐标系的原点附近 —— 正好压在主音量滑块上。
inline SoundLockLayout sound_lock_layout(float x, float w, float card_y,
                                         const VolumeCardMetrics& m) {
  SoundLockLayout lay;
  if (!m.lock_on) return lay;

  for (int i = 0; i < kSoundLockBandCount; ++i) {
    const float row_y = card_y + m.band_y + static_cast<float>(i) * (kSoundLockBandRowH +
                                                                    kSoundLockBandRowGap);
    lay.rows[i] = sound_lock_band_row(x, w, row_y);
  }
  lay.bar = lay.rows[0].bar;
  lay.limit_hit = Box{lay.bar.x, lay.bar.y - kSoundLockBarHitPad, lay.bar.w,
                      kSoundLockBandBlockH + kSoundLockBarHitPad * 2.0f};

  // 档位行：名称列 + 分段控件（每格一个命中矩形）。整块宽度由格数决定，不随窗口拉伸 ——
  // 分段控件的格子一旦变宽就会与「选中态高亮」的视觉重量脱节，也与设置页的主题选择器不一致。
  lay.speed_label = Box{x, card_y + m.speed_y, kSoundLockSpeedLabelW, kSoundLockSpeedRowH};
  const float seg_x = x + kSoundLockSpeedLabelW + kInnerGap;
  lay.speed_seg = Box{seg_x, card_y + m.speed_y, kSoundLockSpeedSegW, kSoundLockSpeedRowH};
  for (int i = 0; i < kSoundLockSpeedCells; ++i) {
    lay.speed_cells[i] = Box{seg_x + static_cast<float>(i) * kSoundLockSpeedCellW,
                             card_y + m.speed_y, kSoundLockSpeedCellW, kSoundLockSpeedRowH};
  }

  lay.custom_open = m.custom_open;
  if (m.custom_open) {
    for (int i = 0; i < 2; ++i) {
      const float row_y =
          card_y + m.custom_y + static_cast<float>(i) * (kSoundLockSpeedRowH + kRowGap);
      lay.custom[i] = sound_lock_custom_row(x, w, row_y);
    }
  }

  // 峰值灵敏度行 + 代价提示行。几何与响应速度档位行同源（同名宽列、同格宽、同整块宽），
  // 所以两行的分段控件左缘 / 右缘严格对齐 —— 「两套档位控件长得不一样」本身就是 bug 观感。
  lay.peak_label = Box{x, card_y + m.peak_y, kSoundLockSpeedLabelW, kSoundLockPeakRowH};
  const float peak_seg_x = x + kSoundLockSpeedLabelW + kInnerGap;
  lay.peak_seg = Box{peak_seg_x, card_y + m.peak_y, kSoundLockPeakSegW, kSoundLockPeakRowH};
  for (int i = 0; i < kSoundLockPeakCells; ++i) {
    lay.peak_cells[i] = Box{peak_seg_x + static_cast<float>(i) * kSoundLockSpeedCellW,
                            card_y + m.peak_y, kSoundLockSpeedCellW, kSoundLockPeakRowH};
  }
  // 提示行占满内容宽（调用方画之前自行 ellipsize）：宽度取 w 而不是「分段控件右侧剩下的那点」，
  // 因为提示文案说的是整行档位的代价，不属于任何一格。
  lay.peak_hint = Box{x, card_y + m.peak_hint_y,
                      std::max(w, 0.0f), kSoundLockPeakHintH};
  return lay;
}

// ───────────────────────── 亮度卡片（每块屏一行） ─────────────────────────

inline constexpr float kBrightnessFirstRowY = 46.0f;  // 标题行下方第一条滑块行

// ── 屏幕信息展开块（3.18.0）──
//
// 每块屏一个「小标题 + 10 行『字段：值』」的字段列表。字段行数**恒定**：高度因此只由
// 屏数决定，采集结果晚到时卡片不跳版（同一纪律见声音锁区：绝不挪动用户正在交互的行）。
inline constexpr float kBrightnessInfoGap = 12.0f;      // 滑块区 → 信息块
inline constexpr float kBrightnessInfoTitleH = 22.0f;   // 每块屏的小标题行高
inline constexpr float kBrightnessInfoRowH = 20.0f;     // 单个「字段：值」行高
inline constexpr float kBrightnessInfoLabelW = 84.0f;   // 字段名列宽（每块屏的字段共用一列）
// 每块屏的字段行数（固定）。3.18.1 起是 12 行：加了「制造商」与「HDR 状态」——
// 制造商按 Twinkle Tray 的做法单独列出（型号里常被厂商掺进型号串，分开才搜得到）；
// HDR 状态用来解释「亮度已拉满但画面仍暗」——HDR 下本工具调的是 SDR 亮度那一档。
inline constexpr int kBrightnessInfoFieldRows = 12;
inline constexpr int kMaxBrightnessInfoMonitors = 4;    // 信息块最多列出几块屏（超出折叠为计数）

struct BrightnessCardMetrics {
  float height = 0;
  float first_row_y = kBrightnessFirstRowY;
  int rows = 0;      // 画出的逐屏滑块行数（0 块屏时为 0，改用一行占位文案）
  int overflow = 0;  // 因超出上限被折叠的屏数
  // 屏幕信息块：仅在展开时有意义（否则恒为 0 / info_y = 0）。
  float info_y = 0;      // 信息块首块屏的起点 y（相对卡片顶）
  int info_rows = 0;     // 实际列出的屏数（封顶 kMaxBrightnessInfoMonitors）
  int info_overflow = 0; // 因封顶未列出的屏数
};

// 一块屏的字段块高度（小标题 + 10 行字段）。
inline constexpr float kBrightnessInfoBlockH =
    kBrightnessInfoTitleH + static_cast<float>(kBrightnessInfoFieldRows) * kBrightnessInfoRowH;

// info_expanded / info_monitor_count 都带默认值：既有调用点（单参）与既有单测
// 不需要改动，收起态的布局因此是逐字未变。
//
// info_monitor_count 由调用方传「max(monitors.size(), monitor_info.size())」：屏数从
// monitors 取（每次刷新都有），所以采集在途时算出的高度与采到之后完全一致，不会跳版。
inline BrightnessCardMetrics brightness_card(int monitor_count, bool info_expanded = false,
                                             int info_monitor_count = 0) {
  BrightnessCardMetrics m;
  const int count = std::max(monitor_count, 0);
  m.rows = brightness_rows(count);
  m.overflow = count - m.rows;

  float bottom = m.first_row_y;
  if (m.rows > 0) {
    bottom += static_cast<float>(m.rows) * kRowH + static_cast<float>(m.rows - 1) * kRowGap;
  } else {
    bottom += kHintLineH;  // 未检测到显示器 / 正在读取
  }
  if (m.overflow > 0) bottom += kRowGap + kHintLineH;

  if (info_expanded) {
    m.info_y = bottom + kBrightnessInfoGap;
    const int info_count = std::max(info_monitor_count, 0);
    m.info_rows = std::min(info_count, kMaxBrightnessInfoMonitors);
    m.info_overflow = info_count - m.info_rows;

    bottom = m.info_y;
    if (m.info_rows > 0) {
      bottom += static_cast<float>(m.info_rows) * kBrightnessInfoBlockH +
                static_cast<float>(m.info_rows - 1) * kBrightnessInfoGap;
    } else {
      bottom += kHintLineH;  // 没有显示器：占一行说明，不画空块
    }
    if (m.info_overflow > 0) bottom += kRowGap + kHintLineH;
  }

  m.height = bottom + kCardPad;
  return m;
}

inline float brightness_monitor_row_y(const BrightnessCardMetrics& m, int row) {
  return m.first_row_y + static_cast<float>(row) * (kRowH + kRowGap);
}

// 第 monitor 块屏（字段块，不含小标题）的起点 y。
inline float brightness_info_monitor_y(const BrightnessCardMetrics& m, int monitor) {
  return m.info_y + static_cast<float>(monitor) * (kBrightnessInfoBlockH + kBrightnessInfoGap);
}

// 第 monitor 块屏里第 field 行字段的 y（field 从 0 到 kBrightnessInfoFieldRows-1）。
inline float brightness_info_field_y(const BrightnessCardMetrics& m, int monitor, int field) {
  return brightness_info_monitor_y(m, monitor) + kBrightnessInfoTitleH +
         static_cast<float>(field) * kBrightnessInfoRowH;
}

// 按 index 从逐屏亮度列表里取一块屏：屏幕信息与亮度是两份独立采集的结果，靠同一个
// index 空间配对。取不到（该屏刚拔掉 / 亮度还没读到）返回 nullptr，由调用方显示「未知」。
inline const display::MonitorBrightness* brightness_at(
    const std::vector<display::MonitorBrightness>& monitors, int index) {
  for (const auto& monitor : monitors) {
    if (monitor.index == index) return &monitor;
  }
  return nullptr;
}

// 面板物理尺寸文案。0 = 未知（见 display::MonitorInfo 的降级约定）—— 文案里必须能
// 看出「未知」，不能显示成「0 cm」，否则用户分不清是真测到 0 还是没测到。
inline std::string monitor_size_text(int width_cm, int height_cm) {
  const bool has_w = width_cm > 0;
  const bool has_h = height_cm > 0;
  // 两边都没有时别拼成「未知 × 未知 cm」——那句话读起来像坏掉了。
  if (!has_w && !has_h) return "未知";
  const std::string w = has_w ? std::to_string(width_cm) : std::string("未知");
  const std::string h = has_h ? std::to_string(height_cm) : std::string("未知");
  return w + " × " + h + " cm";
}

// ───────────────────────── 行几何 ─────────────────────────

// 一条滑块行的四段几何：名称列（可选）+ 滑块整行热区 + 右端读数 + 尾部控件（可选）。
// 按「右 → 左」依次扣除尾部控件与读数列，剩下的全给滑块：滑块是拖动目标，
// 热区取整行而不是细轨（细轨既难点中也不好按住拖，与页面既有约定一致）。
struct SliderRow {
  Box label;     // 名称列；w == 0 表示本行不画名称
  Box slider;    // 滑块整行热区
  Box value;     // 右端读数
  Box trailing;  // 尾部控件（会话行的静音开关）；w == 0 表示没有
};

inline SliderRow slider_row(float x, float w, float y, bool with_name, bool with_trailing) {
  SliderRow r;
  float right = x + w;

  if (with_trailing) {
    r.trailing = Box{right - kSwitchW, y + (kRowH - kSwitchH) * 0.5f, kSwitchW, kSwitchH};
    right -= kSwitchW + kInnerGap;
  }

  r.value = Box{right - kValueW, y, kValueW, kRowH};
  right = r.value.x - kInnerGap;

  float slider_x = x;
  if (with_name) {
    r.label = Box{x, y, kNameW, kRowH};
    slider_x = x + kNameW + kInnerGap;
  }
  r.slider = Box{slider_x, y, std::max(0.0f, right - slider_x), kRowH};  // 卡片过窄时钳到 0
  return r;
}

// 软件音量行：名称 + 滑块 + 读数 + 静音开关。
inline SliderRow session_row(float x, float w, float y) {
  return slider_row(x, w, y, true, true);
}

// 逐屏亮度行：名称 + 滑块 + 读数（没有尾部控件）。
inline SliderRow brightness_row(float x, float w, float y) {
  return slider_row(x, w, y, true, false);
}

// ───────────────────────── 软件音量行 ─────────────────────────

// 真值来自 volume::SessionInfo；界面值三级优先：拖动中 → 在途下发 → 真值。
// 与主音量滑块同一约定（见 gui/display_intent.h）：拖动期间只改本地值、松手才下发，
// 松手后到结果回来之间由在途意图顶住，避免被「产生于拖动之前」的刷新结果拉回去。
struct SessionRow {
  volume::SessionInfo info;
  display_intent::Pending volume_set;  // 音量在途下发（monitor_index 恒 -1）
  display_intent::Pending mute_set;    // 静音在途下发（value 编码 1/0）
  bool drag_active = false;            // 本行正被拖动
  int drag_value = 0;                  // 拖动中的本地值
};

inline int session_volume_shown(const SessionRow& row) {
  if (row.drag_active) return row.drag_value;
  return display_intent::shown_value(row.volume_set, row.info.volume);
}

inline bool session_muted_shown(const SessionRow& row) {
  if (row.mute_set.active) return row.mute_set.value != 0;
  return row.info.muted;
}

inline void session_begin_volume(SessionRow& row, uint64_t seq, int volume) {
  display_intent::begin(row.volume_set, seq, volume, -1);
}

inline void session_begin_mute(SessionRow& row, uint64_t seq, bool muted) {
  display_intent::begin(row.mute_set, seq, muted ? 1 : 0, -1);
}

inline void session_settle(SessionRow& row, uint64_t seq) {
  display_intent::settle(row.volume_set, seq);
  display_intent::settle(row.mute_set, seq);
}

// 会话同一性：枚举顺序不可依赖，身份只能由 (pid, session_id) 决定；
// 系统声音会话的 pid 不可信，按标志匹配。session_id 读不到（空串）时退化为按进程匹配,
// 宁可把同一进程的多条会话当成同一行，也不要把同一条会话拆成两行来回跳。
inline bool session_same_key(const volume::SessionInfo& a, const volume::SessionInfo& b) {
  if (a.system_sounds != b.system_sounds) return false;
  if (a.pid != b.pid) return false;
  if (a.session_id.empty() || b.session_id.empty()) return true;
  return a.session_id == b.session_id;
}

// 全量真值落地：按 (pid, session_id) 匹配保留既有行的在途意图与拖动值，
// 新会话追加、消失的移除，最终顺序即真值顺序（volume::session_display_less 已排好）。
inline void apply_session_truth(std::vector<SessionRow>& rows,
                               const std::vector<volume::SessionInfo>& truth) {
  std::vector<SessionRow> next;
  next.reserve(truth.size());
  std::vector<char> taken(rows.size(), 0);
  for (const auto& info : truth) {
    SessionRow row;
    for (std::size_t i = 0; i < rows.size(); ++i) {
      if (taken[i] != 0 || !session_same_key(rows[i].info, info)) continue;
      taken[i] = 1;
      row = std::move(rows[i]);  // 保留在途意图与拖动值，刷新不会让滑块抽搐
      break;
    }
    row.info = info;  // 真值一律以本次枚举为准
    next.push_back(std::move(row));
  }
  rows = std::move(next);
}

// 单条结果落地（一次音量/静音下发只回投被操作的那一条）。
// 找不到时追加一行：那一行是操作与枚举之间新出现的会话，不追加它就要等下次全量刷新
// 才可见，而用户此刻正看着自己刚拖出来的值。
inline void apply_session_patch(std::vector<SessionRow>& rows, const volume::SessionInfo& one) {
  for (auto& row : rows) {
    if (!session_same_key(row.info, one)) continue;
    row.info = one;
    return;
  }
  SessionRow row;
  row.info = one;
  rows.push_back(std::move(row));
}

// ───────────────────────── 逐屏亮度行 ─────────────────────────

// 真值仍是 dp.monitors（唯一真源：快捷面板、merge_monitor_brightness、远程指令都读它），
// 这里只放「行自己的」在途意图与拖动值，按 monitor index 与 monitors 对齐。
struct BrightnessRow {
  int monitor_index = -1;  // 对应 display::MonitorBrightness::index
  display_intent::Pending set;
  bool drag_active = false;
  int drag_value = 0;
};

inline int brightness_row_of(const std::vector<BrightnessRow>& rows, int monitor_index) {
  for (std::size_t i = 0; i < rows.size(); ++i) {
    if (rows[i].monitor_index == monitor_index) return static_cast<int>(i);
  }
  return -1;
}

// 把行状态对齐到（新的）逐屏真值列表：按 monitor index 迁移在途意图与拖动值，
// 新增的屏补默认行、拔掉的屏丢弃，顺序与 monitors 保持一致（下标即行号）。
inline void align_brightness_rows(std::vector<BrightnessRow>& rows,
                                 const std::vector<display::MonitorBrightness>& monitors) {
  std::vector<BrightnessRow> next;
  next.reserve(monitors.size());
  std::vector<char> taken(rows.size(), 0);
  for (const auto& monitor : monitors) {
    BrightnessRow row;
    row.monitor_index = monitor.index;
    for (std::size_t i = 0; i < rows.size(); ++i) {
      if (taken[i] != 0 || rows[i].monitor_index != monitor.index) continue;
      taken[i] = 1;
      row = std::move(rows[i]);
      row.monitor_index = monitor.index;
      break;
    }
    next.push_back(std::move(row));
  }
  rows = std::move(next);
}

// ───────────────────────── 闲置检测卡片（3.19.0）─────────────────────────
//
// 高度**恒定**：与「屏幕信息」块同一纪律 —— 数据在途 / 探测结论变化都不许让卡片跳版，
// 否则用户正在拖别的滑块时整页会往上跳一截。状态行恒占位（空态也占一行）。
namespace idle_card_layout {

inline constexpr float kTitleY = 12.0f;
inline constexpr float kSubtitleY = 44.0f;  // 标题行与小标题/说明行之间留更大间距
inline constexpr float kSegmentedY = 58.0f;
inline constexpr float kSegmentedH = 32.0f;
inline constexpr float kSegmentedCellW = 104.0f;   // 4 格 = 416，窄窗口也放得下
inline constexpr int kSegmentedCells = idle_watch_math::kActionCount;  // 单一真源：动作格数
inline constexpr float kMinutesY = 100.0f;
inline constexpr float kDimY = 136.0f;
inline constexpr float kStatusY = 172.0f;
inline constexpr float kCostY = 194.0f;
inline constexpr float kRowH = 28.0f;
inline constexpr float kInputW = 64.0f;
inline constexpr float kApplyW = 68.0f;
inline constexpr float kCardH = 222.0f;

}  // namespace idle_card_layout

struct IdleCardMetrics {
  float height = idle_card_layout::kCardH;
  float title_y = idle_card_layout::kTitleY;
  float subtitle_y = idle_card_layout::kSubtitleY;
  float segment_w = idle_card_layout::kSegmentedCellW;
  Box segments;
  float minutes_label_y = 0.0f;
  Box minutes_input;
  Box minutes_apply;
  float dim_label_y = 0.0f;
  Box dim_input;
  Box dim_apply;
  float status_y = idle_card_layout::kStatusY;
  float cost_y = idle_card_layout::kCostY;
};

// x/y 是卡片左上角；w 是卡片宽度。所有内部矩形都是**绝对坐标**（与页面其它卡片同约定）。
inline IdleCardMetrics idle_card(float x, float y, float w) {
  using namespace idle_card_layout;
  // 名字必须写限定：display_page_math 自己也有一份 kRowH(32)，using-directive 把两处并进
  // 同一作用域后裸写 kRowH 是 C2872「不明确的符号」（编译期拦下，不会静默取错值）。
  constexpr float row_h = idle_card_layout::kRowH;
  IdleCardMetrics m;
  m.segments = Box{x + kCardPad, y + kSegmentedY,
                   kSegmentedCellW * static_cast<float>(kSegmentedCells), kSegmentedH};
  // 标签与右端控件同一行的垂直基准：行高 28、标签在行内居中（沿用「提前量」那一行的做法）。
  m.minutes_label_y = y + kMinutesY + 6.0f;
  m.minutes_input = Box{x + w - kCardPad - kApplyW - 8.0f - kInputW, y + kMinutesY, kInputW, row_h};
  m.minutes_apply = Box{x + w - kCardPad - kApplyW, y + kMinutesY, kApplyW, row_h};
  m.dim_label_y = y + kDimY + 6.0f;
  m.dim_input = Box{x + w - kCardPad - kApplyW - 8.0f - kInputW, y + kDimY, kInputW, row_h};
  m.dim_apply = Box{x + w - kCardPad - kApplyW, y + kDimY, kApplyW, row_h};
  m.status_y = y + kStatusY;
  m.cost_y = y + kCostY;
  m.height = kCardH;
  return m;
}

// ───────────────────────── 定时亮度卡片（3.22.0）─────────────────────────
//
// 高度只随两件事变化：新建表单是否展开、计划条数。表单里「每周」那一行**恒占位**
//（不选每周时画成禁用），因此切重复方式不会让卡片长高或变矮 —— 与声音锁 / 闲置检测
// 同一条纪律：用户正在点的控件不许在自己脚下挪位置。
//
// 本卡的列表不封顶（条目上限由 bright_schedule::kMaxEntries 兜住）：每一条都必须能被
// 用户看到并删掉，折叠成「另有 N 条」等于藏起一条删不掉的计划。
namespace bright_card_layout {

inline constexpr float kTitleY = 12.0f;
inline constexpr float kSubtitleY = 34.0f;
inline constexpr float kFormTop = 62.0f;      // 表单首行（相对卡片顶）
inline constexpr float kFormRowH = 34.0f;     // 表单行距（28 高 + 6 间隙）
inline constexpr int kFormRows = 4;           // 时刻/亮度、重复/次数/目标、执行日期、保存
inline constexpr float kLabelW = 64.0f;       // 左侧字段名列宽（各行共用一列）
// 行内元素间距直接复用外层的 kInnerGap：本命名空间刻意**不**再定义同名常量 ——
// 本文件的几何函数里有 `using namespace bright_card_layout;`，同名常量会与外层构成
// C2872「不明确的符号」（idle_card 的 kRowH 也踩过同一处，那里靠显式限定绕开）。
inline constexpr float kTimeInputW = 84.0f;   // "HH:MM" + 内边距
inline constexpr float kPickW = 56.0f;        // 「选择」按钮
inline constexpr float kPercentInputW = 64.0f;
inline constexpr float kPercentUnitW = 20.0f; // 右端「%」
inline constexpr float kRepeatLabelW = 56.0f;
// 4 格「一次性 / 每天 / 工作日 / 每周」。格宽 64 是**按最窄窗口（约 700 逻辑宽度）**
// 反推的上限：再宽一格，第二行右端的目标屏按钮就会越过卡片内边距。
inline constexpr float kRepeatCellW = 64.0f;
inline constexpr float kCountLabelW = 76.0f;  // 「重复次数」4 个字
inline constexpr float kCountInputW = 64.0f;
// 「目标：全部屏」/「目标：DISPLAY2」：128 刚好放下 8 个字符 + 省略号，再长由页面截断。
inline constexpr float kTargetW = 128.0f;
inline constexpr float kWeekdayCellW = 34.0f;
inline constexpr float kWeekdayGap = 4.0f;
inline constexpr float kActionW = 68.0f;      // 保存 / 取消
inline constexpr float kRowActionW = 56.0f;   // 列表行尾「删除」
inline constexpr float kRowTimeW = 52.0f;     // 列表行的时刻列
inline constexpr float kRowNextW = 104.0f;    // 列表行的「下次执行」列
inline constexpr float kNewButtonW = 104.0f;
inline constexpr float kNewButtonH = 28.0f;
inline constexpr float kButtonH = 28.0f;
inline constexpr float kListTop = 62.0f;      // 表单收起时列表首行的起点（相对卡片顶）

}  // namespace bright_card_layout

struct BrightScheduleCardMetrics {
  float height = 0;
  float subtitle_y = bright_card_layout::kSubtitleY;
  Box new_button;  // 「新建」/「收起」

  // ── 表单（form_open == false 时这些 Box 全是 0）──
  Box time_label;
  Box time_input;
  Box time_pick;
  Box percent_label;
  Box percent_input;
  Box percent_unit;
  Box repeat_label;
  Box repeat_seg;
  float repeat_cell_w = bright_card_layout::kRepeatCellW;
  Box count_label;
  Box count_input;
  Box target;  // 目标屏循环按钮
  Box weekday_label;
  float weekday_y = 0;
  float weekday_cell_w = bright_card_layout::kWeekdayCellW;
  Box save;
  Box cancel;
  float error_y = 0;
  float error_x = 0;
  float error_w = 0;

  // ── 列表 ──
  float list_y = 0;
  int rows = 0;
  float row_h = 0;
};

// x/y 是卡片左上角，w 是卡片宽度；内部矩形一律绝对坐标（与页面其它卡片同约定）。
inline BrightScheduleCardMetrics bright_schedule_card(float x, float y, float w, int row_count,
                                                     bool form_open) {
  using namespace bright_card_layout;
  BrightScheduleCardMetrics m;
  const float left = x + kCardPad;
  const float right = x + w - kCardPad;

  m.subtitle_y = y + kSubtitleY;
  m.new_button = Box{right - kNewButtonW, y + 10.0f, kNewButtonW, kNewButtonH};

  float bottom = form_open ? (y + kFormTop + static_cast<float>(kFormRows) * kFormRowH + 10.0f)
                           : (y + kListTop);

  if (form_open) {
    const float row1 = y + kFormTop;
    const float row2 = row1 + kFormRowH;
    const float row3 = row2 + kFormRowH;
    const float row4 = row3 + kFormRowH;

    // 第一行：时刻 + 选择 | 亮度 + %
    m.time_label = Box{left, row1, kLabelW, kButtonH};
    m.time_input = Box{left + kLabelW + kInnerGap, row1, kTimeInputW, kButtonH};
    m.time_pick = Box{m.time_input.x + kTimeInputW + kInnerGap, row1, kPickW, kButtonH};
    const float percent_x = m.time_pick.x + kPickW + 24.0f;
    m.percent_label = Box{percent_x, row1, 40.0f, kButtonH};
    m.percent_input = Box{percent_x + 40.0f + kInnerGap, row1, kPercentInputW, kButtonH};
    m.percent_unit = Box{m.percent_input.x + kPercentInputW + 4.0f, row1, kPercentUnitW, kButtonH};

    // 第二行：重复分段 | 重复次数 | 目标屏
    m.repeat_label = Box{left, row2, kRepeatLabelW, kButtonH};
    m.repeat_seg = Box{left + kRepeatLabelW + kInnerGap, row2,
                       kRepeatCellW * 4.0f, kButtonH};
    const float count_x = m.repeat_seg.x + m.repeat_seg.w + 16.0f;
    m.count_label = Box{count_x, row2, kCountLabelW, kButtonH};
    m.count_input = Box{count_x + kCountLabelW + kInnerGap, row2, kCountInputW, kButtonH};
    m.target = Box{m.count_input.x + kCountInputW + 12.0f, row2, kTargetW, kButtonH};

    // 第三行：执行日期（周几方块，恒占位）
    m.weekday_label = Box{left, row3, kLabelW, kButtonH};
    m.weekday_y = row3;
    m.weekday_cell_w = kWeekdayCellW;

    // 第四行：错误文案（左）+ 保存 / 取消（右对齐）
    m.error_x = left;
    m.error_y = row4 + 6.0f;
    m.cancel = Box{right - kActionW, row4, kActionW, kButtonH};
    m.save = Box{m.cancel.x - kInnerGap - kActionW, row4, kActionW, kButtonH};
    m.error_w = std::max(m.save.x - kInnerGap - left, 0.0f);
  }

  m.list_y = bottom;
  m.row_h = kRowH;
  m.rows = std::max(row_count, 0);

  float list_bottom = m.list_y;
  if (m.rows > 0) {
    list_bottom += static_cast<float>(m.rows) * kRowH +
                   static_cast<float>(m.rows - 1) * kRowGap;
  } else {
    list_bottom += kHintLineH;  // 空态占一行说明，不画空块
  }
  m.height = (list_bottom - y) + kCardPad;
  return m;
}

// 第 row 行（绝对 y）。
inline float bright_schedule_row_y(const BrightScheduleCardMetrics& m, int row) {
  return m.list_y + static_cast<float>(row) * (m.row_h + kRowGap);
}

// 列表行内的四段几何：时刻列 / 描述列 / 下次执行列 / 行尾按钮。
struct BrightScheduleRowBoxes {
  Box time;
  Box detail;
  Box next;
  Box action;
};

inline BrightScheduleRowBoxes bright_schedule_row(float x, float w, float y, float row_h) {
  BrightScheduleRowBoxes boxes;
  using namespace bright_card_layout;
  boxes.time = Box{x, y, kRowTimeW, row_h};
  boxes.action = Box{x + w - kRowActionW, y, kRowActionW, row_h};
  boxes.next = Box{boxes.action.x - kInnerGap - kRowNextW, y, kRowNextW, row_h};
  const float detail_x = boxes.time.x + kRowTimeW + kInnerGap;
  const float detail_right = boxes.next.x - kInnerGap;
  boxes.detail = Box{detail_x, y, std::max(detail_right - detail_x, 0.0f), row_h};
  return boxes;
}

}  // namespace display_page_math
}  // namespace gui
