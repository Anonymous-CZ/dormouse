// 单元测试：热键 OSD 浮层的几何 / 文案 / alpha 曲线纯逻辑（gui/osd_math.h）。
//
// 覆盖点（这些全都是「画出来看一眼觉得没问题、换台机器/换个状态就错位」的契约）：
//   - 副行有无决定卡片高度：没有副行时不留空行程（96），有副行时 120；
//   - 卡片内所有矩形都在卡片范围内、互不重叠（文案画到卡片外是离屏看不出来的错位）；
//   - 右下角落点：多屏负坐标（副屏在主屏左侧）、工作区偏移（任务栏在顶部）、
//     卡片比工作区还大，三种情况都要落在可见范围内；
//   - 进度比例钳制到 [0,1]（负数宽度的矩形会让 GDI+ 画出诡异图形）；
//   - alpha：保持段恒 255、淡出段单调递减且落在 (0,255)、到期恒 0、负 elapsed 视为刚显示；
//   - 淡出在**生产节拍**（200ms 一档）上仍可见：遍历全部采样相位都要采到 ≥ 2 个中间 alpha；
//   - 文案：0% / 100% / 静音 / 光标屏不支持 / N = 1 不产副行 / N >= 2 产副行。

#include <algorithm>
#include <cstdio>
#include <string>

#include "gui/osd_math.h"

namespace {

int g_fail = 0;

#define CHECK(cond, name)                                                     \
  do {                                                                        \
    if (cond) {                                                               \
      std::printf("[PASS] %s\n", name);                                       \
    } else {                                                                  \
      std::printf("[FAIL] %s\n", name);                                       \
      ++g_fail;                                                               \
    }                                                                         \
  } while (0)

namespace m = gui::osd_math;

// 高度与排布：无副行 96、有副行 120；副行只在 has_sub 时占位。
void test_layout() {
  const m::Card plain = m::layout(false);
  const m::Card with_sub = m::layout(true);
  CHECK(plain.height == 96.0f, "无副行卡片高 96");
  CHECK(with_sub.height == 120.0f, "有副行卡片高 120");
  CHECK(plain.height == m::card_height(false), "card_height 与 layout 一致（无副行）");
  CHECK(with_sub.height == m::card_height(true), "card_height 与 layout 一致（有副行）");
  CHECK(plain.width == 264.0f && with_sub.width == 264.0f, "卡片宽 264");
  CHECK(!plain.has_sub && with_sub.has_sub, "has_sub 反映入参");
  CHECK(plain.sub.w == 0.0f && plain.sub.h == 0.0f, "无副行时副行槽位为 0");
  CHECK(plain.bar.y == 74.0f && plain.bar.h == 6.0f, "进度条 y=74 h=6");
  CHECK(with_sub.sub.y == 88.0f && with_sub.sub.h == 16.0f, "副行 y=88 h=16");
  CHECK(plain.value.x == 50.0f, "值行起点 = 内边距 + 图标宽 + 间距");
}

// 所有矩形都在卡片内、且值行 / 进度条 / 副行不重叠。
void test_boxes_inside_card() {
  for (int has_sub = 0; has_sub <= 1; ++has_sub) {
    const m::Card c = m::layout(has_sub != 0);
    const m::Box boxes[] = {c.icon, c.value, c.bar, c.sub};
    bool inside = true;
    for (const auto& b : boxes) {
      if (b.w <= 0.0f || b.h <= 0.0f) continue;
      if (b.x < 0.0f || b.y < 0.0f || b.x + b.w > c.width || b.y + b.h > c.height) {
        inside = false;
      }
    }
    CHECK(inside, has_sub ? "有副行：各元素都在卡片内" : "无副行：各元素都在卡片内");
    CHECK(c.icon.x + c.icon.w <= c.value.x, "图标与值行不重叠");
    CHECK(c.bar.y >= c.value.y + c.value.h, "进度条在值行下方");
    if (has_sub) CHECK(c.sub.y >= c.bar.y + c.bar.h, "副行在进度条下方");
  }
}

// 进度比例：钳制到 [0,1]；0 与 100 都不得产生负宽度或超宽。
void test_fraction() {
  CHECK(m::fraction(0) == 0.0f, "0% 为空");
  CHECK(m::fraction(50) == 0.5f, "50% 一半");
  CHECK(m::fraction(100) == 1.0f, "100% 满格");
  CHECK(m::fraction(-10) == 0.0f, "负值钳到 0");
  CHECK(m::fraction(140) == 1.0f, "超 100 钳到 1");
}

// 落点：右下角留 kMargin；负坐标工作区不越界；卡片大于工作区时退化为左上角。
void test_position() {
  int x = 0, y = 0;
  // 主屏 1920x1080，工作区 (0,0)-(1920,1040)，卡片 264x96
  m::position(0, 0, 1920, 1040, 264, 96, &x, &y);
  CHECK(x == 1920 - 264 - 24, "右下角：右边距 24");
  CHECK(y == 1040 - 96 - 24, "右下角：下边距 24");
  CHECK(x + 264 <= 1920 && y + 96 <= 1040, "不超出工作区");

  // 副屏在主屏左侧：工作区坐标为负
  m::position(-1920, 0, 1920, 1040, 264, 96, &x, &y);
  CHECK(x >= -1920 && x + 264 <= 0, "负坐标工作区不越界");
  CHECK(x == -288 && y == 920, "负坐标工作区取整不向零截断（边距仍是 24）");

  // 任务栏在顶部：工作区 y 偏移
  m::position(100, 40, 1920, 1000, 264, 96, &x, &y);
  CHECK(x >= 100 && y >= 40, "工作区偏移时落点跟随");
  CHECK(x + 264 <= 2020 && y + 96 <= 1040, "工作区偏移时不越界");

  // 小屏：卡片比工作区还大 -> 工作区左上角，不出现半张卡片在屏外
  m::position(0, 0, 200, 80, 264, 96, &x, &y);
  CHECK(x == 0 && y == 0, "小屏退化为工作区左上角");
}

// alpha：保持段 255、淡出段单调、到期 0、负值视为刚显示。
void test_alpha() {
  CHECK(m::alpha_at(-1) == 255, "负 elapsed 视为刚显示");
  CHECK(m::alpha_at(0) == 255, "起点不透明");
  CHECK(m::alpha_at(m::kHoldMs - 1) == 255, "保持段最后一毫秒仍不透明");
  CHECK(m::alpha_at(m::kHoldMs) == 255, "保持段结束那一拍仍不透明");
  CHECK(m::alpha_at(m::kTotalMs) == 0, "到期为 0");
  CHECK(m::alpha_at(m::kTotalMs + 1) == 0, "过期恒 0");
  const int mid = m::alpha_at(m::kHoldMs + m::kFadeMs / 2);
  CHECK(mid > 0 && mid < 255, "淡出中点落在 (0,255)");
  bool monotonic = true;
  int prev = 256;
  for (int64_t t = m::kHoldMs; t <= m::kTotalMs; t += 25) {
    const int a = m::alpha_at(t);
    if (a > prev) monotonic = false;
    prev = a;
  }
  CHECK(monotonic, "淡出段单调不增");
  CHECK(!m::expired_at(m::kTotalMs - 1), "到期前 1ms 未过期");
  CHECK(m::expired_at(m::kTotalMs), "到期即过期");
}

// 生产节拍采样：alpha 只在主窗口 200ms 一档的心跳上跳变，淡出必须在那个网格上仍然可见
//（历史上 kFadeMs 恰好等于心跳周期，淡出窗口落不到任何采样点，实机表现是「到点直接消失」）。
void test_fade_visible_at_production_cadence() {
  constexpr int64_t kBeat = 200;  // = paint_cadence::kActiveIntervalMs
  int worst = 1000;
  for (int64_t phase = 0; phase < kBeat; ++phase) {
    int samples = 0;
    for (int64_t t = phase; t <= m::kTotalMs; t += kBeat) {
      const int a = m::alpha_at(t);
      if (a > 0 && a < 255) ++samples;
    }
    worst = std::min(worst, samples);
  }
  CHECK(worst >= 2, "任意采样相位下淡出段都至少采到 2 个中间 alpha");
}

// 文案：百分比 / 不支持 / 静音 / 屏数。
void test_text() {
  CHECK(m::value_text(false, 62) == "62%", "普通百分比");
  CHECK(m::value_text(false, 0) == "0%", "0% 照常显示");
  CHECK(m::value_text(false, 100) == "100%", "100% 照常显示");
  CHECK(m::value_text(true, 62) == "不支持", "不支持时忽略百分比");

  CHECK(m::subtitle_text(false, false, 0).empty(), "音量未静音无副行");
  CHECK(m::subtitle_text(false, true, 0) == "静音中", "静音副行");
  CHECK(m::subtitle_text(false, false, 1).empty(), "单屏亮度无副行");
  CHECK(m::subtitle_text(false, false, 3) == "全部 3 块屏已一并调节", "多屏亮度副行");
  CHECK(m::subtitle_text(true, false, 2) == "已调节其他 2 块屏", "光标屏不支持时的副行");
  CHECK(m::subtitle_text(true, false, 0).empty(), "光标屏不支持且无其他屏：无副行");

  CHECK(!m::has_subtitle(false, false, 0), "has_subtitle 与文案一致（无）");
  CHECK(m::has_subtitle(false, false, 2), "has_subtitle 与文案一致（有）");
}

}  // namespace

int main() {
  test_layout();
  test_boxes_inside_card();
  test_fraction();
  test_position();
  test_alpha();
  test_fade_visible_at_production_cadence();
  test_text();
  if (g_fail == 0) {
    std::printf("\n全部 OSD 几何/文案测试通过\n");
    return 0;
  }
  std::printf("\n%d 项 OSD 几何/文案测试失败\n", g_fail);
  return 1;
}
