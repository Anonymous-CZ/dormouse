// 键盘页（3.43.0）：今日按键热力分布（104 全键盘）。
//
// 页面**只读一份计数快照**，不做任何系统调用：计数在 keyboard_count 的钩子线程里完成，
// 这里每帧取一次 snapshot() 即可。布局/色阶/最高频键的纯逻辑全在 keyboard_heat_math.h
// （无 windows 依赖、有单测），本文件只负责把它画出来。
//
// 104 键分三簇横向排布：主键区（15 单位）+ 编辑/方向键区（3 单位）+ 小键盘区（4 单位）。
// 键宽按 KeyDef.flex 相对行内总 flex 分配，行宽固定，因此增删键不会把整块撑出边界。
#include "gui/pages.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <string>

#include "gui/widgets.h"
#include "keyboard_count.h"
#include "keyboard_heat_math.h"

namespace gui {

namespace {

Color to_color(std::uint32_t rgb) {
  return Color(static_cast<std::uint8_t>((rgb >> 16) & 0xFF),
               static_cast<std::uint8_t>((rgb >> 8) & 0xFF),
               static_cast<std::uint8_t>(rgb & 0xFF));
}

// 画一个键帽：底填充 + 描边 + 居中标签 + 「高频小圆点 / 巅峰加粗边框」。
void draw_keycap(void* gfx, const Palette& p, const RectF& r,
                 const keyboard_heat::KeyDef& def, std::uint32_t count, float intensity,
                 bool is_peak) {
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
  (void)p;
}

// 一行等 flex 的键帽（主键区 / 导航区通用）。返回该行右边界。
void draw_key_row(void* gfx, const Palette& p, float x, float y, float row_w,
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
        top.found && count > 0 && std::strcmp(keyboard_heat::display_name(keys[i]),
                                              top.full_name) == 0;
    draw_keycap(gfx, p, RectF(cx, y, w, key_h), keys[i], count, intensity, is_peak);
    cx += w + key_gap;
  }
}

template <int N>
void draw_key_row(void* gfx, const Palette& p, float x, float y, float row_w,
                  const keyboard_heat::KeyDef (&keys)[N], float key_h, float key_gap,
                  const std::uint32_t* counts, float max_count,
                  const keyboard_heat::TopKey& top) {
  draw_key_row(gfx, p, x, y, row_w, keys, N, key_h, key_gap, counts, max_count, top);
}

// F 行含不等宽 gap：逐个元素推进，键帽宽度同样按 flex 占比分配。
void draw_f_row(void* gfx, const Palette& p, float x, float y, float row_w,
                const keyboard_heat::FRowItem* items, int n, float key_h, float key_gap,
                const std::uint32_t* counts, float max_count,
                const keyboard_heat::TopKey& top) {
  float total_flex = 0.0f;
  int key_count_slots = 0;
  for (int i = 0; i < n; ++i) {
    total_flex += items[i].flex;
    if (!items[i].gap) ++key_count_slots;
  }
  if (total_flex <= 0.0f) return;
  // 只对「键与键之间」留 gap（gap 占位本身不额外留缝，用 flex 宽度表达间距）。
  const float avail = row_w - key_gap * static_cast<float>(std::max(0, key_count_slots - 1));
  const float unit = avail / total_flex;
  float cx = x;
  for (int i = 0; i < n; ++i) {
    const float w = unit * items[i].flex;
    if (!items[i].gap) {
      const std::uint32_t count = keyboard_heat::key_count(items[i].key, counts);
      const float intensity = max_count > 0.0f ? count / max_count : 0.0f;
      const bool is_peak =
          top.found && count > 0 && std::strcmp(keyboard_heat::display_name(items[i].key),
                                                top.full_name) == 0;
      draw_keycap(gfx, p, RectF(cx, y, w, key_h), items[i].key, count, intensity, is_peak);
      cx += w + key_gap;
    } else {
      cx += w;
    }
  }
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

}  // namespace

float draw_page_keyboard(FrameContext& fc, const Layout& page_layout) {
  const Palette& p = fc.palette();
  void* gfx = fc.gfx();
  const float l_x = page_layout.x;
  const float l_w = page_layout.w;
  float y = page_layout.y;

  draw_text(gfx, "键盘", l_x, y, 3, p.text_primary);
  draw_text(gfx, "今日按键热力分布（104 全键盘）", l_x, y + 30, 1, p.text_tertiary);
  y += 52;

  // 取一份当日快照，并把「最高频键」一次算好（页面绘制与徽章同源）。
  const keyboard_count::Snapshot snap = keyboard_count::snapshot();
  const std::uint32_t* counts = snap.counts.data();
  const keyboard_heat::TopKey top = keyboard_heat::top_key(counts);
  const float max_count = static_cast<float>(std::max<std::uint32_t>(top.count, 5));

  // 键宽按 22 个标准单位（主 15 + 导航 3 + 小键盘 4）+ 两个簇间距铺满可用宽度。
  constexpr float kInnerPad = 12.0f;
  constexpr float kClusterGap = 12.0f;
  constexpr float kKeyGap = 3.0f;
  constexpr int kTotalUnits = 15 + 3 + 4;
  const float avail = l_w - 2 * kInnerPad - 2 * kClusterGap;
  const float unit = avail / static_cast<float>(kTotalUnits);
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
  // 主键区最高：F 行 + 段间距 + 5 行字母区。
  const float main_cluster_h = row_step + kSectionGap + 5 * row_step;
  const float nav_cluster_h = row_step + kSectionGap + 2 * row_step + kArrowDivider + 2 * row_step;
  const float numpad_cluster_h = 5 * row_step;
  const float cluster_h = std::max({main_cluster_h, nav_cluster_h, numpad_cluster_h});
  const float chassis_h = cluster_h + 2 * kInnerPad;

  draw_card(gfx, RectF(l_x, y, l_w, chassis_h));
  y += chassis_h + 16;

  // ── 主键区 ──
  draw_f_row(gfx, p, main_x, top_y, main_w,
             keyboard_heat::kMainFRow,
             static_cast<int>(std::size(keyboard_heat::kMainFRow)), key_h, kKeyGap, counts,
             max_count, top);
  float ay = top_y + row_step + kSectionGap;
  draw_key_row(gfx, p, main_x, ay, main_w, keyboard_heat::kNumRow, key_h, kKeyGap, counts,
               max_count, top);
  ay += row_step;
  draw_key_row(gfx, p, main_x, ay, main_w, keyboard_heat::kQwertyRow, key_h, kKeyGap, counts,
               max_count, top);
  ay += row_step;
  draw_key_row(gfx, p, main_x, ay, main_w, keyboard_heat::kAsdfRow, key_h, kKeyGap, counts,
               max_count, top);
  ay += row_step;
  draw_key_row(gfx, p, main_x, ay, main_w, keyboard_heat::kZxcvRow, key_h, kKeyGap, counts,
               max_count, top);
  ay += row_step;
  draw_key_row(gfx, p, main_x, ay, main_w, keyboard_heat::kBottomRow, key_h, kKeyGap, counts,
               max_count, top);

  // ── 编辑 / 方向键区 ──
  float ny = top_y;
  draw_key_row(gfx, p, nav_x, ny, nav_w, keyboard_heat::kNavSysRow, key_h, kKeyGap, counts,
               max_count, top);
  ny += row_step + kSectionGap;
  draw_key_row(gfx, p, nav_x, ny, nav_w, keyboard_heat::kNavEditRow1, key_h, kKeyGap, counts,
               max_count, top);
  ny += row_step;
  draw_key_row(gfx, p, nav_x, ny, nav_w, keyboard_heat::kNavEditRow2, key_h, kKeyGap, counts,
               max_count, top);
  ny += row_step + kArrowDivider;
  // 方向键：倒 T 型（第一行中间 ↑，两侧空位；第二行 ← ↓ →）。
  {
    const float cell = nav_w / 3.0f;
    const auto& up = keyboard_heat::kArrowRow1[1].key;
    const std::uint32_t up_c = keyboard_heat::key_count(up, counts);
    const bool up_peak = top.found && up_c > 0 &&
                         std::strcmp(keyboard_heat::display_name(up), top.full_name) == 0;
    draw_keycap(gfx, p, RectF(nav_x + cell, ny, cell - kKeyGap, key_h), up, up_c,
                max_count > 0 ? up_c / max_count : 0.0f, up_peak);
    const keyboard_heat::KeyDef arrow_row2[3] = {
        keyboard_heat::kArrowRow2[0].key, keyboard_heat::kArrowRow2[1].key,
        keyboard_heat::kArrowRow2[2].key};
    draw_key_row(gfx, p, nav_x, ny + row_step, nav_w, arrow_row2, 3, key_h, kKeyGap, counts,
                 max_count, top);
  }

  // ── 小键盘区（4 列 × 5 行网格，支持跨行跨列）──
  {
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
      draw_keycap(gfx, p, RectF(kx, ky, kw, kh), nk.key, c,
                  max_count > 0 ? c / max_count : 0.0f, peak);
    }
  }

  // ── 底部：图例 + 今日最高频键徽章 ──
  const float footer_y = y;
  draw_legend(gfx, p, l_x, footer_y);
  y = footer_y + 30;

  {
    const RectF badge(l_x, y, l_w, 46);
    draw_card(gfx, badge);
    if (top.found && snap.total > 0) {
      const double pct = 100.0 * static_cast<double>(top.count) / static_cast<double>(snap.total);
      char buf[256];
      std::snprintf(buf, sizeof(buf), "今日最高频键：%s  %u 次 · %.1f%%",
                    top.full_name, static_cast<unsigned>(top.count), pct);
      draw_text(gfx, "今日最高频键", l_x + 16, y + 8, 5, p.text_tertiary);
      draw_text(gfx, buf, l_x + 16, y + 22, 1, p.text_primary);
    } else {
      draw_text(gfx, "今日最高频键", l_x + 16, y + 8, 5, p.text_tertiary);
      draw_text(gfx, "今日暂无按键记录", l_x + 16, y + 22, 1, p.text_tertiary);
    }
    y += 46;
  }

  y += 12;
  draw_text(gfx, "统计自本机键盘钩子，仅保留今日数据，重启后清零", l_x, y, 5, p.text_tertiary,
            false, 18);
  y += 18;

  return y;
}

}  // namespace gui
