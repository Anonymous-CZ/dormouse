// 「数据」页（3.43.0，原「键盘」页）：核心指标概览 + 近期活动图表 + 今日按键热力分布。
//
// 页面**只读快照**，不做任何系统调用：按键计数在 keyboard_count 的钩子线程、鼠标计数在
// mouse_count 的钩子线程、每日历史在 gui/stats_host（本页只调它的 snapshot() 拿合并视图）。
// 区间聚合 / 日均 / 峰值 / 像素→米 / 布局裁剪 / 悬浮卡片落位的纯逻辑全在
// stats_daily.h 与 keyboard_heat_math.h（都无 windows 依赖、都有单测），本文件只负责画。
//
// 三条必须守住的约定：
//   1) 键帽进命中表（data_key_cmd(下标)）才能判悬停：绘制帧不做系统调用，hover 只能来自
//      命中表。本帧画出来的键帽几何存在 g_keycaps 里，**只在同一帧内**取用（命中表每帧重建，
//      跨帧保存的矩形会与画面错位）。
//   2) 悬浮卡片只画在键盘卡片内边界之内（keyboard_heat_math::keycap_tip_place）：顶部两行
//      保持向下翻转，绝不越过卡片顶边压住上方的图表区，也不越出内容裁剪区被切掉。
//      折线图浮卡同理，走 stats_daily::chart_tip_place，安全区是「绘图区内边界 ∩ 内容可视区」。
//      折线图的最近点由光标横向相对位置算（stats_daily::nearest_point_index），光标坐标读
//      UiState::hover_x —— window.cpp 在 WM_MOUSEMOVE 里记的（绘制帧不做系统调用）。
//   3) 布局档位（104/87/68%/60）只影响**画什么**：键宽单位按 keyboard_heat::layout_units 分摊，
//      写死 22 会让 87/68/60 布局右侧留下大片空白；标题文案与档位同源（layout_title）。
//      68% 档（用户那把 SKYLOONG GK68HE）没有 F 行、没有编辑簇、没有小键盘：主键区每行 15u，
//      行尾再补 1u 右列（del / pg up / pg dn），方向键在底行行尾、↑ 在第 4 行行尾，整档 16u
//      一个簇。几何全在 keyboard_heat 的 k68Row1..k68Row5 里，页面只按 flex 分摊 —— 别在这里
//      另抄一份键宽表，否则「页面画了某个键、统计却不认它」这种错只会在某一档露出来。
#include "gui/pages.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <string>
#include <vector>

#include "gui/stats_host.h"
#include "gui/widgets.h"
#include "keyboard_count.h"
#include "keyboard_heat_math.h"
#include "mouse_count.h"
#include "stats_daily.h"

namespace gui {

namespace {

Color to_color(std::uint32_t rgb) {
  return Color(static_cast<std::uint8_t>((rgb >> 16) & 0xFF),
               static_cast<std::uint8_t>((rgb >> 8) & 0xFF),
               static_cast<std::uint8_t>(rgb & 0xFF));
}

// ── 本帧画出来的键帽（悬浮提示用）──
// 只在本帧内有效：画完键盘后立刻按 hover 取用，绝不跨帧读取（见文件头约定 1）。
struct KeyCapInfo {
  RectF rect;
  const char* full_name = "";
  std::uint32_t count = 0;
};

std::array<KeyCapInfo, kDataKeyCmdMax> g_keycaps;
int g_keycap_count = 0;

// 画一个键帽：底填充 + 描边 + 居中标签 + 「高频小圆点 / 巅峰加粗边框」，并登记命中（悬停用）。
void draw_keycap(FrameContext& fc, const RectF& r, const keyboard_heat::KeyDef& def,
                 std::uint32_t count, float intensity, bool is_peak) {
  void* gfx = fc.gfx();
  const keyboard_heat::KeyHeatStyle style =
      keyboard_heat::compute_key_heat_style(count, intensity);
  fill_rounded_safe(gfx, r, to_color(style.bg), 4);
  draw_rounded_stroke(gfx, r, to_color(style.border), 4, is_peak ? 2.0f : 1.0f);
  // 标签居中（字体 5 = 小号 11，键帽尺寸下最协调）。
  const float tw = measure_text(def.label, 5);
  draw_text(gfx, def.label, r.x + (r.w - tw) / 2.0f, r.y, 5, to_color(style.text), true, r.h);
  // 非巅峰但有按键的键：右上角一个小圆点提示「有热度」。
  if (count > 0 && !is_peak && style.accent != 0) {
    fill_rounded_safe(gfx, RectF(r.x + r.w - 8, r.y + 4, 4, 4), to_color(style.accent), 2);
  }

  // 命中 + 本帧几何（悬浮卡片取用）。键帽数超过槽位上限时只跳过提示，不影响绘制。
  if (g_keycap_count < kDataKeyCmdMax) {
    const int index = g_keycap_count++;
    g_keycaps[static_cast<std::size_t>(index)] = KeyCapInfo{r, keyboard_heat::display_name(def),
                                                            count};
    fc.register_hit(r, data_key_cmd(index));
  }
}

// 一行等 flex 的键帽（主键区 / 导航区通用）。
void draw_key_row(FrameContext& fc, float x, float y, float row_w,
                  const keyboard_heat::KeyDef* keys, int n, float key_h, float key_gap,
                  const std::uint32_t* counts, float max_count,
                  const keyboard_heat::TopKey& top) {
  float total_flex = 0.0f;
  for (int i = 0; i < n; ++i) total_flex += keys[i].flex;
  if (total_flex <= 0.0f) return;
  const float avail = row_w - key_gap * static_cast<float>(n - 1);
  float cx = x;
  for (int i = 0; i < n; ++i) {
    const float w = avail * (keys[i].flex / total_flex);
    const std::uint32_t count = keyboard_heat::key_count(keys[i], counts);
    const float intensity = max_count > 0.0f ? count / max_count : 0.0f;
    const bool is_peak =
        top.found && count > 0 &&
        std::strcmp(keyboard_heat::display_name(keys[i]), top.full_name) == 0;
    draw_keycap(fc, RectF(cx, y, w, key_h), keys[i], count, intensity, is_peak);
    cx += w + key_gap;
  }
}

template <int N>
void draw_key_row(FrameContext& fc, float x, float y, float row_w,
                  const keyboard_heat::KeyDef (&keys)[N], float key_h, float key_gap,
                  const std::uint32_t* counts, float max_count,
                  const keyboard_heat::TopKey& top) {
  draw_key_row(fc, x, y, row_w, keys, N, key_h, key_gap, counts, max_count, top);
}

// F 行含不等宽 gap：逐个元素推进，键帽宽度同样按 flex 占比分配。
void draw_f_row(FrameContext& fc, float x, float y, float row_w,
                const keyboard_heat::FRowItem* items, int n, float key_h, float key_gap,
                const std::uint32_t* counts, float max_count,
                const keyboard_heat::TopKey& top) {
  float total_flex = 0.0f;
  int key_slots = 0;
  for (int i = 0; i < n; ++i) {
    total_flex += items[i].flex;
    if (!items[i].gap) ++key_slots;
  }
  if (total_flex <= 0.0f) return;
  // 只对「键与键之间」留 gap（gap 占位本身不额外留缝，用 flex 宽度表达间距）。
  const float avail = row_w - key_gap * static_cast<float>(std::max(0, key_slots - 1));
  const float unit = avail / total_flex;
  float cx = x;
  for (int i = 0; i < n; ++i) {
    const float w = unit * items[i].flex;
    if (!items[i].gap) {
      const std::uint32_t count = keyboard_heat::key_count(items[i].key, counts);
      const float intensity = max_count > 0.0f ? count / max_count : 0.0f;
      const bool is_peak =
          top.found && count > 0 &&
          std::strcmp(keyboard_heat::display_name(items[i].key), top.full_name) == 0;
      draw_keycap(fc, RectF(cx, y, w, key_h), items[i].key, count, intensity, is_peak);
      cx += w + key_gap;
    } else {
      cx += w;
    }
  }
}

// 倒 T 方向键（3 单位宽：第一行中间 ↑、两侧空位；第二行 ← ↓ →）。
// 只服务 104/87 的编辑簇 —— 68% 配列的方向键是主键区行尾的 1u 键帽（k68Row4 的 ↑ 与
// k68Row5 的 ← ↓ →），不走这份几何：那才是用户键盘上真实的位置。
void draw_arrow_cluster(FrameContext& fc, float x, float y, float w, float key_h, float key_gap,
                        float row_step, const std::uint32_t* counts, float max_count,
                        const keyboard_heat::TopKey& top) {
  const float cell = w / 3.0f;
  const auto& up = keyboard_heat::kArrowRow1[1].key;
  const std::uint32_t up_c = keyboard_heat::key_count(up, counts);
  const bool up_peak =
      top.found && up_c > 0 && std::strcmp(keyboard_heat::display_name(up), top.full_name) == 0;
  draw_keycap(fc, RectF(x + cell, y, cell - key_gap, key_h), up, up_c,
              max_count > 0 ? up_c / max_count : 0.0f, up_peak);
  const keyboard_heat::KeyDef arrow_row2[3] = {
      keyboard_heat::kArrowRow2[0].key, keyboard_heat::kArrowRow2[1].key,
      keyboard_heat::kArrowRow2[2].key};
  draw_key_row(fc, x, y + row_step, w, arrow_row2, 3, key_h, key_gap, counts, max_count, top);
}

// 68% 配列第 1 行行尾的旋钮区：两颗旋钮**不是按键**（走硬件自己的通道，到不了 Windows，
// 没有 VK 可计），因此不登记命中、不参与计数，只画成无计数的装饰 —— 右列（del / pg up /
// pg dn 那一竖列）的第 1 行本来就是旋钮，画上去才和用户手里那把键盘对得上。
void draw_knob_decor(void* gfx, const Palette& p, const RectF& slot) {
  const float r = std::min(slot.h * 0.26f, slot.w * 0.2f);
  const float cy = slot.y + slot.h * 0.5f;
  draw_dot(gfx, slot.x + slot.w * 0.28f, cy, r, p.stroke_control);
  draw_dot(gfx, slot.x + slot.w * 0.72f, cy, r, p.stroke_control);
}

// 一条四档色阶图例（闲置 → 峰值），用四个实心小方块近似原始 CSS 渐变。
void draw_legend(void* gfx, const Palette& p, float x, float y) {
  draw_text(gfx, "闲置 / 0", x, y, 5, p.text_tertiary, true, 18);
  float sx = x + 62;
  const std::uint32_t bars[4] = {0x3A2B5C, 0x6D28D9, 0xE0457B, 0xF97316};
  for (int i = 0; i < 4; ++i) {
    fill_rounded_safe(gfx, RectF(sx + static_cast<float>(i) * 22, y + 3, 20, 12),
                      to_color(bars[i]), 3);
  }
  draw_text(gfx, "极高频", sx + 4 * 22 + 6, y, 5, p.text_tertiary, true, 18);
}

// ── 分段选择器（四档布局 / 四档区间共用）──
// 一格一个命令；悬停下标由页面按 hover_id 换算（命中表里没有分段控件的 BtnState）。
void draw_seg_row(FrameContext& fc, const RectF& rect, const std::vector<std::string>& items,
                  int selected, const std::vector<int>& slots) {
  const int n = static_cast<int>(items.size());
  if (n <= 0) return;
  Segmented seg;
  seg.items = items;
  seg.selected = std::clamp(selected, 0, n - 1);
  seg.rect = rect;
  seg.hover = -1;
  const int hover_cmd = static_cast<int>(fc.hover_id());
  if (is_data_page_slot_cmd(hover_cmd)) {
    const int hover_slot = hover_cmd - kDataPageCmdBase;
    for (int i = 0; i < n && i < static_cast<int>(slots.size()); ++i) {
      if (slots[static_cast<std::size_t>(i)] == hover_slot) {
        seg.hover = i;
        break;
      }
    }
  }
  const float cell_w = rect.w / static_cast<float>(n);
  for (int i = 0; i < n && i < static_cast<int>(slots.size()); ++i) {
    fc.register_hit(RectF(rect.x + static_cast<float>(i) * cell_w, rect.y, cell_w, rect.h),
                    data_page_cmd(slots[static_cast<std::size_t>(i)]));
  }
  draw_segmented(fc.gfx(), seg);
}

// ── KPI 卡片 ──
// 四张等宽卡：标签（小号）+ 数值（大号）+ 可选单位。数值一律千分位，避免 6 位数字读错位。
void draw_kpi_card(void* gfx, const Palette& p, const RectF& r, const char* label,
                   const std::string& value, const char* unit, const Color& dot) {
  draw_card(gfx, r);
  fill_rounded_safe(gfx, RectF(r.x + 14, r.y + 15, 8, 8), dot, 4);
  draw_text(gfx, label, r.x + 28, r.y + 10, 5, p.text_tertiary, true, 18);
  const float vw = draw_text(gfx, value, r.x + 14, r.y + 34, 2, p.text_primary);
  if (unit != nullptr && *unit != '\0') {
    draw_text(gfx, unit, r.x + 14 + vw + 6, r.y + 34, 1, p.text_tertiary, true, 24);
  }
}

// 浮卡底：与 overlays::draw_tooltip 同一套观感（control_alt 底 + stroke_strong 描边），
// 深浅两套主题下都与卡片有对比，但比 Toast 安静。键帽浮卡与点击细分浮卡共用。
void draw_float_card(void* gfx, const Palette& p, const RectF& tip) {
  fill_rounded_safe(gfx, tip, p.control_alt, 6.0f);
  draw_rounded_stroke(gfx, tip, p.stroke_strong, 6.0f);
}

// 悬停点的本帧几何（浮卡锚点）：draw_activity_chart 填、draw_chart_tip 取用。
// 与 g_keycaps 同一条约定 —— **只在同一帧内有效**：命中表每帧重建，跨帧保存的坐标会与
// 画面错位（浮卡飘在上一帧那个点上）。
struct ChartHoverAnchor {
  float point_x = 0.0f;
  float point_y = 0.0f;
};

// ── 近期活动折线图 ──
// 只用 GDI+ 直线 + 圆点 + 坐标轴刻度（本工程自绘无 CSS 渐变 / 动画），配色对齐页面深色主题。
// hover 是被悬停的数据点下标（-1 = 没悬停，由 stats_daily::nearest_point_index 选出）：
// 该点加大加亮、并在它的 X 处画一条淡竖线作参考线，锚点坐标回填给 out（浮卡取用）。
void draw_activity_chart(void* gfx, const Palette& p, const RectF& plot,
                         const std::vector<stats_daily::Point>& pts, int hover,
                         ChartHoverAnchor* out) {
  constexpr int kGridCount = 5;  // 4 等分 → 5 条网格线
  double raw_max = 0.0;
  for (const auto& pt : pts) raw_max = std::max(raw_max, static_cast<double>(pt.keys));
  const double y_max = stats_daily::nice_y_max(raw_max);

  // Y 轴网格 + 刻度值（0 到 y_max 四等分）。
  for (int i = 0; i < kGridCount; ++i) {
    const double value = y_max * static_cast<double>(i) / 4.0;
    const float gy = plot.y + plot.h - static_cast<float>(i) / 4.0f * plot.h;
    draw_hline(gfx, plot.x, plot.x + plot.w, gy, i == 0 ? p.stroke_control : p.stroke_card);
    const std::string label = stats_daily::format_axis(value);
    const float lw = measure_text(label, 5);
    draw_text(gfx, label, plot.x - 8 - lw, gy - 7, 5, p.text_tertiary, false, 14);
  }

  if (pts.empty()) {
    draw_text(gfx, "暂无数据", plot.x + 12, plot.y + plot.h / 2 - 8, 1, p.text_tertiary);
    return;
  }

  const int n = static_cast<int>(pts.size());
  const auto x_at = [&](int i) {
    if (n <= 1) return plot.x + plot.w / 2.0f;
    return plot.x + plot.w * static_cast<float>(i) / static_cast<float>(n - 1);
  };
  const auto y_at = [&](std::uint64_t keys) {
    const double ratio = static_cast<double>(keys) / y_max;
    return plot.y + plot.h - static_cast<float>(std::min(1.0, std::max(0.0, ratio))) * plot.h;
  };

  // 参考线：悬停点的 X 处一条淡竖线（画在折线与圆点之下，别喧宾夺主）。
  if (hover >= 0 && hover < n) {
    const float hx = x_at(hover);
    draw_polyline(gfx, {PolyPoint{hx, plot.y}, PolyPoint{hx, plot.y + plot.h}}, p.stroke_control,
                  1.0f);
  }

  std::uint64_t peak = 0;
  for (const auto& pt : pts) peak = std::max(peak, pt.keys);

  std::vector<PolyPoint> line;
  line.reserve(static_cast<std::size_t>(n));
  for (int i = 0; i < n; ++i) {
    line.push_back(PolyPoint{x_at(i), y_at(pts[static_cast<std::size_t>(i)].keys)});
  }
  draw_polyline(gfx, line, p.accent, 2.0f);
  for (int i = 0; i < n; ++i) {
    const auto& pt = pts[static_cast<std::size_t>(i)];
    const float px = x_at(i);
    const float py = y_at(pt.keys);
    if (i == hover) {
      // 悬停点：比峰值点再大一圈（淡底 + 实心点），并把它当浮卡锚点回填。
      draw_dot(gfx, px, py, 6.5f, p.accent_subtle);
      draw_dot(gfx, px, py, 4.0f, p.accent);
      if (out != nullptr) {
        out->point_x = px;
        out->point_y = py;
      }
    } else if (pt.keys > 0 && pt.keys == peak) {
      // 峰值点加一圈淡底 + 更大的实心点：一眼能看出哪天最多。
      draw_dot(gfx, px, py, 5.0f, p.accent_subtle);
      draw_dot(gfx, px, py, 3.0f, p.accent);
    } else {
      draw_dot(gfx, px, py, 2.5f, pt.keys > 0 ? p.accent : p.stroke_strong);
    }
  }

  // X 轴标签：只画均匀取出的几个下标（30 天全画会糊成一片），首尾各留一个。
  const int max_labels = std::max(2, static_cast<int>(plot.w / 56.0f) + 1);
  for (const int i : stats_daily::x_tick_indices(n, max_labels)) {
    const std::string& label = pts[static_cast<std::size_t>(i)].label;
    const float lw = measure_text(label, 5);
    float lx = x_at(i) - lw / 2.0f;
    lx = std::min(std::max(lx, plot.x), plot.x + plot.w - lw);
    draw_text(gfx, label, lx, plot.y + plot.h + 8, 5, p.text_tertiary, false, 14);
  }
}

// 键帽悬浮卡片：键名 + 今日按键次数 + 占比。落位走纯函数（顶部行向下翻转）。
void draw_keycap_tip(FrameContext& fc, const RectF& chassis, std::uint64_t today_total) {
  const int hover_cmd = static_cast<int>(fc.hover_id());
  if (!is_data_key_cmd(hover_cmd)) return;
  const int index = data_key_index_of(hover_cmd);
  if (index < 0 || index >= g_keycap_count) return;

  const KeyCapInfo& kc = g_keycaps[static_cast<std::size_t>(index)];
  void* gfx = fc.gfx();
  const Palette& p = fc.palette();

  char count_buf[64];
  std::snprintf(count_buf, sizeof(count_buf), "今日 %u 次",
                static_cast<unsigned>(kc.count));
  const double pct = today_total > 0
                         ? 100.0 * static_cast<double>(kc.count) / static_cast<double>(today_total)
                         : 0.0;
  char pct_buf[64];
  std::snprintf(pct_buf, sizeof(pct_buf), "占比 %.1f%%", pct);

  const float text_w = std::max({measure_text(kc.full_name, 0), measure_text(count_buf, 5),
                                 measure_text(pct_buf, 5)});
  const float tip_w = std::max(112.0f, text_w + 24.0f);
  constexpr float kTipH = 62.0f;

  const keyboard_heat::TipPoint pt = keyboard_heat::keycap_tip_place(
      kc.rect.x, kc.rect.y, kc.rect.w, kc.rect.h, tip_w, kTipH, chassis.x + 4, chassis.y + 4,
      chassis.x + chassis.w - 4, chassis.y + chassis.h - 4);
  const RectF tip(pt.x, pt.y, tip_w, kTipH);
  draw_float_card(gfx, p, tip);
  draw_text(gfx, kc.full_name, tip.x + 12, tip.y + 8, 0, p.text_primary);
  draw_text(gfx, count_buf, tip.x + 12, tip.y + 28, 5, p.text_secondary);
  draw_text(gfx, pct_buf, tip.x + 12, tip.y + 44, 5, p.text_tertiary);
}

// 「今日鼠标点击」KPI 卡片的细分浮卡：各按键名 + 次数（+ 占点击总数的百分比）。
//
// 为什么只在悬停时显示、而不是把六行常驻在卡片里：卡片只有 74 高、四张并排，常驻六行会把
// 数值挤成两行小字，而「总数」才是概览要回答的问题。细分属于「想细看时才要」的信息。
// 行与占比全部来自 stats_daily::click_breakdown（与单测同一份），不在页面里另写一遍，
// 否则漏一行侧键这种错只有悬停时才看得出来。
void draw_clicks_tip(FrameContext& fc, const RectF& anchor, const stats_daily::DayStat& d,
                     const RectF& safe) {
  void* gfx = fc.gfx();
  const Palette& p = fc.palette();

  const std::uint64_t total = d.clicks();
  const std::string head = "今日鼠标点击 " + stats_daily::format_count(total) + " 次";

  struct Row {
    std::string label;
    std::string count;
    std::string pct;
  };
  std::vector<Row> rows;
  float label_w = 0.0f, count_w = 0.0f, pct_w = 0.0f;
  for (const auto& item : stats_daily::click_breakdown(d)) {
    Row row;
    row.label = item.label;
    row.count = stats_daily::format_count(item.count) + " 次";
    if (item.is_click) {
      const double pct = total > 0
                             ? 100.0 * static_cast<double>(item.count) / static_cast<double>(total)
                             : 0.0;
      char buf[32];
      std::snprintf(buf, sizeof(buf), "%.1f%%", pct);
      row.pct = buf;
    }
    label_w = std::max(label_w, measure_text(row.label, 5));
    count_w = std::max(count_w, measure_text(row.count, 5));
    pct_w = std::max(pct_w, measure_text(row.pct, 5));
    rows.push_back(std::move(row));
  }

  constexpr float kPadX = 12.0f;
  constexpr float kRowH = 20.0f;
  constexpr float kHeadH = 26.0f;
  const float tip_w =
      std::max(kPadX * 2 + label_w + 18 + count_w + (pct_w > 0 ? 10 + pct_w : 0),
               measure_text(head, 0) + kPadX * 2);
  const float tip_h = 10 + kHeadH + kRowH * static_cast<float>(rows.size()) + 8;

  // 默认挂在卡片下方；下方越界才翻到上方（与键帽浮卡同一套落位规则）。
  const keyboard_heat::TipPoint pt = keyboard_heat::keycap_tip_place(
      anchor.x, anchor.y, anchor.w, anchor.h, tip_w, tip_h, safe.x + 4, safe.y + 4,
      safe.x + safe.w - 4, safe.y + safe.h - 4);
  const RectF tip(pt.x, pt.y, tip_w, tip_h);
  draw_float_card(gfx, p, tip);
  draw_text(gfx, head, tip.x + kPadX, tip.y + 8, 0, p.text_primary);

  float ry = tip.y + 10 + kHeadH;
  for (const auto& row : rows) {
    draw_text(gfx, row.label, tip.x + kPadX, ry, 5, p.text_secondary, true, kRowH);
    // 次数右对齐（贴着占比列），占比再右对齐贴右边距 —— 数字列对齐才好横向比较。
    const float count_x = tip.x + tip_w - kPadX - pct_w - (pct_w > 0 ? 10.0f : 0.0f) - count_w;
    draw_text(gfx, row.count, count_x, ry, 5, p.text_primary, true, kRowH);
    if (!row.pct.empty()) {
      draw_text(gfx, row.pct, tip.x + tip_w - kPadX - pct_w, ry, 5, p.text_tertiary, true, kRowH);
    }
    ry += kRowH;
  }
}

// 折线图悬浮浮卡：时间标签（日粒度「12/30」/ 今日档小时点「14」）+ 该点按键数
// （「2,827 次」）+ 该点占区间总计的百分比。观感与键帽浮卡 / 点击细分浮卡同一套
// （draw_float_card 的底 + 同一组字号），只是内容只有三行。
//
// 占比的分母恒为「区间总计」（summarize 的 total_keys）：**今日档也显示占比**，分母就是
// 24 个小时点之和（= 今天一天的按键数）。不选「今日档隐藏占比」是因为小时点回答的正是
// 「这个小时占今天的多少」，与日粒度「这一天占区间的多少」同一口径即可（见
// stats_daily::point_share_pct 的注释）。区间总计为 0 时不画这一行（一整条 0 线上显示
// 「占 0.0%」比不显示更怪）。
//
// 落位走 stats_daily::chart_tip_place（默认在数据点上方居中、贴顶向下翻转），安全区取
// 「绘图区内边界 ∩ 内容可视区」：页面滚动后绘图区可能有一部分被滚出视口，交集里放不下
// 整张浮卡就不画 —— 绝不画出一张被内容裁剪区切掉一半的浮卡。
void draw_chart_tip(FrameContext& fc, const RectF& plot, const stats_daily::Point& pt,
                    std::uint64_t range_total, const ChartHoverAnchor& anchor) {
  void* gfx = fc.gfx();
  const Palette& p = fc.palette();

  const std::string count = stats_daily::format_count(pt.keys) + " 次";
  const bool show_pct = range_total > 0;
  char pct_buf[64] = {0};
  if (show_pct) {
    // 今日档的小时点说「占今日」，其余粒度说「占区间总计」—— 同一个分母，只是措辞随粒度变。
    std::snprintf(pct_buf, sizeof(pct_buf), pt.hour >= 0 ? "占今日 %.1f%%" : "占区间总计 %.1f%%",
                  stats_daily::point_share_pct(pt.keys, range_total));
  }

  const float text_w = std::max({measure_text(pt.label, 0), measure_text(count, 5),
                                 show_pct ? measure_text(pct_buf, 5) : 0.0f});
  const float tip_w = std::max(112.0f, text_w + 24.0f);
  const float tip_h = show_pct ? 62.0f : 46.0f;  // 与键帽浮卡同高（三行 / 两行）

  const RectF& clip = fc.content_clip();
  const float safe_left = std::max(plot.x + 4.0f, clip.x + 4.0f);
  const float safe_top = std::max(plot.y + 4.0f, clip.y + 4.0f);
  const float safe_right = std::min(plot.x + plot.w - 4.0f, clip.x + clip.w - 4.0f);
  const float safe_bottom = std::min(plot.y + plot.h - 4.0f, clip.y + clip.h - 4.0f);
  if (safe_right - safe_left < tip_w || safe_bottom - safe_top < tip_h) return;

  const keyboard_heat::TipPoint at = stats_daily::chart_tip_place(
      anchor.point_x, anchor.point_y, tip_w, tip_h, safe_left, safe_top, safe_right, safe_bottom);
  const RectF tip(at.x, at.y, tip_w, tip_h);
  draw_float_card(gfx, p, tip);
  draw_text(gfx, pt.label, tip.x + 12, tip.y + 8, 0, p.text_primary);
  draw_text(gfx, count, tip.x + 12, tip.y + 28, 5, p.text_secondary);
  if (show_pct) draw_text(gfx, pct_buf, tip.x + 12, tip.y + 44, 5, p.text_tertiary);
}

}  // namespace

float draw_page_keyboard(FrameContext& fc, const Layout& page_layout) {
  const Palette& p = fc.palette();
  void* gfx = fc.gfx();
  const float l_x = page_layout.x;
  const float l_w = page_layout.w;
  const keyboard_heat::Layout layout = fc.state().keyboard.layout;
  float y = page_layout.y;

  // ── 标题栏（布局三档切换在下方键盘卡片的小节标题行）──
  draw_text(gfx, "数据", l_x, y, 3, p.text_primary);
  y += 44;

  // ── 快照（同一帧内只取一次，KPI / 图表 / 热力图共用同一份数）──
  const keyboard_count::Snapshot kbd = keyboard_count::snapshot();
  const mouse_count::Snapshot ms = mouse_count::snapshot();
  const stats_daily::Store store = stats_host::snapshot();
  const std::uint32_t* counts = kbd.counts.data();
  const keyboard_heat::TopKey top = keyboard_heat::top_key(counts);
  const float max_count = static_cast<float>(std::max<std::uint32_t>(top.count, 5));

  // ── KPI 四卡 ──
  RectF clicks_card;  // 「今日鼠标点击」卡片矩形：悬停细分浮卡的锚点（不悬停时不画浮卡）
  {
    constexpr float kGap = 12.0f;
    constexpr float kCardH = 74.0f;
    const float card_w = (l_w - 3 * kGap) / 4.0f;
    char meters[64];
    std::snprintf(meters, sizeof(meters), "%.1f",
                  stats_daily::pixels_to_meters(ms.distance_px));
    const char* labels[4] = {"历史总按键数", "今日按键数", "今日鼠标点击", "今日鼠标轨迹"};
    const std::string values[4] = {stats_daily::format_count(stats_daily::total_keys(store)),
                                   stats_daily::format_count(kbd.total),
                                   stats_daily::format_count(ms.clicks()), meters};
    const char* units[4] = {"", "次", "次", "m"};
    const Color dots[4] = {p.accent, p.accent_secondary, p.success, p.caution};
    for (int i = 0; i < 4; ++i) {
      const RectF r(l_x + static_cast<float>(i) * (card_w + kGap), y, card_w, kCardH);
      draw_kpi_card(gfx, p, r, labels[i], values[i], units[i], dots[i]);
      if (i == 2) {
        // 只有「今日鼠标点击」进命中表：它是细分浮卡的锚点。卡片本身不可点，
        // 但必须注册命中 —— 绘制帧不做系统调用，hover 只能来自命中表。
        clicks_card = r;
        fc.register_hit(r, data_page_cmd(kDataPageSlotClicksCard));
      }
    }
    y += kCardH + 16;
  }

  // ── 近期活动图表卡 ──
  // 悬停浮卡的材料提到块外：卡片画完才画浮卡（盖在键帽与卡片之上，与另两张浮卡同批）。
  RectF chart_plot;
  std::vector<stats_daily::Point> chart_pts;
  int chart_hover = -1;
  std::uint64_t chart_total = 0;
  ChartHoverAnchor chart_anchor;
  {
    constexpr float kCardH = 236.0f;
    constexpr float kPad = 16.0f;
    const RectF card(l_x, y, l_w, kCardH);
    draw_card(gfx, card);

    const stats_daily::Range range = fc.state().keyboard.range;
    chart_pts = stats_daily::build_series(
        store, range, kbd.day != 0 ? static_cast<int>(kbd.day) : stats_host::today_day());
    const std::vector<stats_daily::Point>& pts = chart_pts;
    const stats_daily::Summary sum = stats_daily::summarize(pts);
    chart_total = sum.total_keys;

    // 区间总计 / 日均 / 峰值（三组标签 + 数值，与 Tools3000 的 summary 行同义）。
    struct SummaryItem {
      const char* label;
      std::string value;
    };
    const SummaryItem items[3] = {
        {"区间总计", stats_daily::format_count(sum.total_keys) + " 次"},
        {"日均", stats_daily::format_count(sum.daily_avg) + " 次"},
        {"峰值", stats_daily::format_count(sum.peak_keys) + " 次"},
    };
    for (int i = 0; i < 3; ++i) {
      const float ix = card.x + kPad + static_cast<float>(i) * 128.0f;
      draw_text(gfx, items[i].label, ix, card.y + 12, 5, p.text_tertiary, true, 18);
      draw_text(gfx, items[i].value, ix, card.y + 28, 1, p.text_primary, true, 18);
    }

    // 右上角：重置今日 + 刷新，左侧是区间三档。
    const RectF reset_rect(card.x + card.w - kPad - 88, card.y + 12, 88, 28);
    {
      Button b;
      b.text = "重置今日";
      b.style = BtnStyle::Subtle;
      b.rect = reset_rect;
      b.tooltip = "清空今天的按键与鼠标统计，历史每日数据保留";
      draw_command_button(fc, b, data_page_cmd(kDataPageSlotResetToday));
    }
    const RectF refresh_rect(card.x + card.w - kPad - 88 - 8 - 72, card.y + 12, 72, 28);
    {
      Button b;
      b.text = "刷新";
      b.style = BtnStyle::Subtle;
      b.rect = refresh_rect;
      b.tooltip = "重新读取今日与历史统计并落盘";
      draw_command_button(fc, b, data_page_cmd(kDataPageSlotRefresh));
    }
    {
      // 四档宽度按最长档名留够（draw_segmented 不截断文字，格子窄了会左右顶出选中框）。
      constexpr float kSegW = 240.0f;
      const RectF seg_rect(refresh_rect.x - 12 - kSegW, card.y + 12, kSegW, 28);
      draw_seg_row(fc, seg_rect, {"今日", "近7天", "本月", "本年"}, stats_daily::range_index(range),
                   {kDataPageSlotRangeToday, kDataPageSlotRangeWeek, kDataPageSlotRangeMonth,
                    kDataPageSlotRangeYear});
    }

    // 绘图区：左侧留给 Y 轴刻度，底部留给 X 轴标签。
    chart_plot = RectF(card.x + 56, card.y + 56, card.w - 56 - 18, card.h - 56 - 44);
    // 整块绘图区进命中表（hover 只能来自命中表 —— 绘制帧不做系统调用）：一个槽位就够，
    // 「最近的那个数据点」由光标横向相对位置算出（见 stats_daily::nearest_point_index）。
    fc.register_hit(chart_plot, data_page_cmd(kDataPageSlotChart));
    if (fc.hover_id() == data_page_cmd(kDataPageSlotChart) && chart_plot.w > 0.0f &&
        fc.state().hover_x >= 0.0f) {
      const float rel = (fc.state().hover_x - chart_plot.x) / chart_plot.w;
      chart_hover = stats_daily::nearest_point_index(chart_pts, static_cast<double>(rel));
    }
    draw_activity_chart(gfx, p, chart_plot, chart_pts, chart_hover, &chart_anchor);
    y += kCardH + 16;
  }

  // ── 键盘热力卡片（按布局档位裁剪键簇）──
  // 小节标题行：标题在左，布局四档切换在右上（紧跟它影响的卡片）。
  {
    char sub[128];
    std::snprintf(sub, sizeof(sub), "今日按键热力分布（%s）",
                  keyboard_heat::layout_title(layout));
    draw_text(gfx, sub, l_x, y + 8, 1, p.text_tertiary);
    // 段控顺序按键盘大小递减（104 → 87 → 68% → 60），由 keyboard_heat::kLayoutSegments 决定；
    // 槽位号则跟落盘下标同序（104=0 / 87=1 / 60=2 / 68%=3），因此这里按下标显式取槽位。
    std::vector<std::string> layout_items;
    std::vector<int> layout_slots;
    float longest = 0.0f;
    for (const keyboard_heat::Layout l : keyboard_heat::kLayoutSegments) {
      layout_items.emplace_back(keyboard_heat::layout_title(l));
      layout_slots.push_back(kDataPageSlotLayout104 + keyboard_heat::layout_index(l));
      longest = std::max(longest, measure_text(layout_items.back(), 0));
    }
    // 宽度按**最长档名**留够（draw_segmented 居中绘制且不截断，格子窄了文字会顶出选中框）。
    const float seg_w =
        (longest + 20.0f) * static_cast<float>(keyboard_heat::kLayoutSegmentCount);
    const RectF seg_rect(l_x + l_w - seg_w, y, seg_w, 30.0f);
    draw_seg_row(fc, seg_rect, layout_items, keyboard_heat::layout_segment_index(layout),
                 layout_slots);
  }
  y += 40;
  const bool show_f_row = keyboard_heat::shows_f_row(layout);
  const bool show_nav = keyboard_heat::shows_nav(layout);
  const bool show_numpad = keyboard_heat::shows_numpad(layout);
  // 68% 配列走自己那五行（主键区 15u + 行尾 1u 右列，方向键在行尾），
  // 不再用「主键区 + 3u 倒 T 方向键簇」的老画法（那是 104/87 编辑簇里的几何）。
  const bool compact68 = keyboard_heat::is_compact68(layout);
  constexpr float kInnerPad = 12.0f;
  constexpr float kClusterGap = 12.0f;
  constexpr float kKeyGap = 3.0f;
  const int clusters = keyboard_heat::layout_clusters(layout);
  const float avail = l_w - 2 * kInnerPad - static_cast<float>(clusters - 1) * kClusterGap;
  const float unit = avail / static_cast<float>(keyboard_heat::layout_units(layout));
  const float key_h = std::clamp(unit * 0.82f, 16.0f, 30.0f);
  const float row_step = key_h + 4.0f;
  constexpr float kSectionGap = 10.0f;
  constexpr float kArrowDivider = 8.0f;

  const float main_x = l_x + kInnerPad;
  const float main_w = 15 * unit;
  const float nav_x = main_x + main_w + kClusterGap;
  const float nav_w = 3 * unit;
  const float numpad_x = nav_x + nav_w + kClusterGap;
  const float numpad_w = 4 * unit;

  const float top_y = y + kInnerPad;
  // 主键区：F 行（68% 没有）+ 段间距 + 5 行字母区。68% 与 60 档的主键区就是底盘高度（5 行）。
  const float main_cluster_h =
      (show_f_row ? row_step + kSectionGap : 0.0f) + 5 * row_step;
  const float nav_cluster_h =
      show_nav ? row_step + kSectionGap + 2 * row_step + kArrowDivider + 2 * row_step : 0.0f;
  const float numpad_cluster_h = show_numpad ? 5 * row_step : 0.0f;
  float cluster_h = main_cluster_h;
  if (show_nav) cluster_h = std::max(cluster_h, nav_cluster_h);
  if (show_numpad) cluster_h = std::max(cluster_h, numpad_cluster_h);
  const float chassis_h = cluster_h + 2 * kInnerPad;

  const RectF chassis(l_x, y, l_w, chassis_h);
  draw_card(gfx, chassis);
  y += chassis_h + 16;

  g_keycap_count = 0;  // 本帧键帽表从零开始

  // ── 主键区 ──
  if (compact68) {
    // 68% 配列：主键区 15u，第 2~5 行行尾再补 1u（del / pg up / pg dn 与底行行尾方向键），
    // 整行 16u。第 1 行行尾那 1u 是两颗旋钮，只画装饰、不计数（见 draw_knob_decor）。
    const float full_w = 16 * unit;
    float ry = top_y;
    draw_key_row(fc, main_x, ry, main_w, keyboard_heat::k68Row1, key_h, kKeyGap, counts,
                 max_count, top);
    draw_knob_decor(gfx, p, RectF(main_x + main_w + kKeyGap, ry, unit - kKeyGap, key_h));
    ry += row_step;
    draw_key_row(fc, main_x, ry, full_w, keyboard_heat::k68Row2, key_h, kKeyGap, counts,
                 max_count, top);
    ry += row_step;
    draw_key_row(fc, main_x, ry, full_w, keyboard_heat::k68Row3, key_h, kKeyGap, counts,
                 max_count, top);
    ry += row_step;
    draw_key_row(fc, main_x, ry, full_w, keyboard_heat::k68Row4, key_h, kKeyGap, counts,
                 max_count, top);
    ry += row_step;
    draw_key_row(fc, main_x, ry, full_w, keyboard_heat::k68Row5, key_h, kKeyGap, counts,
                 max_count, top);
  } else {
    float ay = top_y;
    if (show_f_row) {
      draw_f_row(fc, main_x, top_y, main_w, keyboard_heat::kMainFRow,
                 static_cast<int>(std::size(keyboard_heat::kMainFRow)), key_h, kKeyGap, counts,
                 max_count, top);
      ay += row_step + kSectionGap;
    }
    draw_key_row(fc, main_x, ay, main_w, keyboard_heat::kNumRow, key_h, kKeyGap, counts,
                 max_count, top);
    ay += row_step;
    draw_key_row(fc, main_x, ay, main_w, keyboard_heat::kQwertyRow, key_h, kKeyGap, counts,
                 max_count, top);
    ay += row_step;
    draw_key_row(fc, main_x, ay, main_w, keyboard_heat::kAsdfRow, key_h, kKeyGap, counts,
                 max_count, top);
    ay += row_step;
    draw_key_row(fc, main_x, ay, main_w, keyboard_heat::kZxcvRow, key_h, kKeyGap, counts,
                 max_count, top);
    ay += row_step;
    draw_key_row(fc, main_x, ay, main_w, keyboard_heat::kBottomRow, key_h, kKeyGap, counts,
                 max_count, top);
  }

  // ── 编辑 / 方向键区（68% 与 60 档整簇去掉：68% 的 del / pg up / pg dn 在右列、
  //    方向键在行尾，都已经随主键区那五行画完了）──
  if (show_nav) {
    float ny = top_y;
    draw_key_row(fc, nav_x, ny, nav_w, keyboard_heat::kNavSysRow, key_h, kKeyGap, counts,
                 max_count, top);
    ny += row_step + kSectionGap;
    draw_key_row(fc, nav_x, ny, nav_w, keyboard_heat::kNavEditRow1, key_h, kKeyGap, counts,
                 max_count, top);
    ny += row_step;
    draw_key_row(fc, nav_x, ny, nav_w, keyboard_heat::kNavEditRow2, key_h, kKeyGap, counts,
                 max_count, top);
    ny += row_step + kArrowDivider;
    draw_arrow_cluster(fc, nav_x, ny, nav_w, key_h, kKeyGap, row_step, counts, max_count, top);
  }

  // ── 小键盘区（4 列 × 5 行网格，支持跨行跨列；87 / 68% / 60 档整簇去掉）──
  if (show_numpad) {
    const float cell_w = numpad_w / 4.0f;
    const float v_gap = row_step - key_h;
    for (const auto& nk : keyboard_heat::kNumpadGridKeys) {
      const float kx = numpad_x + static_cast<float>(nk.col - 1) * cell_w;
      const float ky = top_y + static_cast<float>(nk.row - 1) * row_step;
      const float kw = static_cast<float>(nk.col_span) * cell_w - kKeyGap;
      const float kh = static_cast<float>(nk.row_span) * row_step - v_gap;
      const std::uint32_t c = keyboard_heat::key_count(nk.key, counts);
      const bool peak = top.found && c > 0 &&
                        std::strcmp(keyboard_heat::display_name(nk.key), top.full_name) == 0;
      draw_keycap(fc, RectF(kx, ky, kw, kh), nk.key, c,
                  max_count > 0 ? c / max_count : 0.0f, peak);
    }
  }

  // ── 底部：图例 + 今日最高频键徽章 ──
  draw_legend(gfx, p, l_x, y);
  y += 30;

  {
    const RectF badge(l_x, y, l_w, 46);
    draw_card(gfx, badge);
    draw_text(gfx, "今日最高频键", l_x + 16, y + 8, 5, p.text_tertiary);
    if (top.found && kbd.total > 0) {
      const double pct = 100.0 * static_cast<double>(top.count) / static_cast<double>(kbd.total);
      char buf[256];
      std::snprintf(buf, sizeof(buf), "%s  %u 次 · %.1f%%", top.full_name,
                    static_cast<unsigned>(top.count), pct);
      draw_text(gfx, buf, l_x + 16, y + 22, 1, p.text_primary);
    } else {
      draw_text(gfx, "今日暂无按键记录", l_x + 16, y + 22, 1, p.text_tertiary);
    }
    y += 46;
  }

  y += 12;
  draw_text(gfx, "统计自本机键鼠钩子，每日数据保存在 %APPDATA%\\dormouse\\stats_daily.json",
            l_x, y, 5, p.text_tertiary, false, 18);
  y += 18;

  // 悬浮卡片最后画：盖在键帽与卡片之上，且已被限制在安全区域内（顶部行向下翻转）。
  draw_keycap_tip(fc, chassis, kbd.total);
  if (fc.hover_id() == data_page_cmd(kDataPageSlotClicksCard)) {
    // 细分数据取「合并后的今天那条」（stats_host 已把实时计数并进去，与卡片上的总数同源）；
    // 找不到时退回空条目 —— 浮卡显示 0 也比不浮出好（用户会以为悬停坏了）。
    const int today = ms.day != 0 ? ms.day : stats_host::today_day();
    const stats_daily::DayStat* today_stat = stats_daily::find(store, today);
    const stats_daily::DayStat empty{};
    // 安全区取「可见内容区」（未滚动的 base 布局）：浮卡要整张落在视口里，
    // 若用滚动后的 page_layout 定位，滚动之后浮卡会被内容裁剪区切掉。
    const Layout& base = fc.layout();
    const RectF safe(base.x, base.y, base.w, base.h);
    draw_clicks_tip(fc, clicks_card, today_stat != nullptr ? *today_stat : empty, safe);
  }
  if (chart_hover >= 0 && chart_hover < static_cast<int>(chart_pts.size())) {
    // 折线图的数据点浮卡：锚点是本帧画出来的那个悬停点（chart_anchor），
    // 内容取该点的标签与按键数（+ 占区间总计的百分比）。
    draw_chart_tip(fc, chart_plot, chart_pts[static_cast<std::size_t>(chart_hover)], chart_total,
                   chart_anchor);
  }

  return y;
}

}  // namespace gui
