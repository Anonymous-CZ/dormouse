// 单元测试：快捷面板行布局纯函数（gui/quick_panel_math.h）。
// 覆盖点：行数随屏数增长并封顶、面板高度单调、各行互不重叠且落在面板内、
//         滑块热区非负且不与读数/屏名重叠、电源行两按钮等宽且铺满内容区、
//         状态行只在有文案时占位且**不影响任何控件的 y**（底部留白收紧的回归护栏）、
//         声音锁区（紧跟音量、在屏幕亮度之上）的三条平行条几何与「开关只推动下方控件」不变量。
#include <cstdio>

#include "gui/quick_panel_math.h"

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

using namespace gui::quick_panel_math;

// 行数：0/1 块屏都要占一行（用来承载「未检测到显示器」），其余按屏数并封顶。
void test_brightness_rows() {
  CHECK(brightness_rows(0) == 1, "0 块屏占一行");
  CHECK(brightness_rows(1) == 1, "1 块屏一行");
  CHECK(brightness_rows(2) == 2, "2 块屏两行");
  CHECK(brightness_rows(3) == 3, "3 块屏三行");
  CHECK(brightness_rows(4) == 4, "4 块屏四行");
  CHECK(brightness_rows(5) == kMaxBrightnessRows, "5 块屏封顶");
  CHECK(brightness_rows(64) == kMaxBrightnessRows, "远超上限同样封顶");
}

// 高度随行数单调增长，且行数变化只影响亮度区高度。
void test_height_monotonic() {
  const auto m1 = metrics(1, true);
  const auto m2 = metrics(2, true);
  const auto m4 = metrics(4, true);
  CHECK(m1.height < m2.height, "两行比一行高");
  CHECK(m2.height < m4.height, "四行比两行高");
  CHECK(m4.height == metrics(5, true).height, "超过上限后高度不再增长");
  CHECK(m1.height > 0, "高度为正");

  // 行数变化只推后亮度区之后的区块，标题/音量区不动。
  CHECK(m1.title_y == m4.title_y, "标题行位置与行数无关");
  CHECK(m1.volume_label_y == m4.volume_label_y, "音量标签行位置与行数无关");
  CHECK(m1.volume_slider_y == m4.volume_slider_y, "音量滑块行位置与行数无关");
  CHECK(m1.brightness_y == m4.brightness_y, "亮度区起点与行数无关");
  CHECK(m1.power_y < m4.power_y, "亮度行更多时电源行下移");
  CHECK(m1.status_y < m4.status_y, "亮度行更多时状态行下移");
}

// 区块顺序与不重叠：标题 < 音量标签 < 音量滑块 < 声音锁开关行 < 亮度 < 电源 < 状态 < 底边。
// 声音锁必须排在**亮度之前**（用户明确要求：它紧跟着音量，不吊在最下面）。
void test_block_order() {
  bool all_ok = true;
  for (const int count : {0, 1, 2, 3, 4, 8}) {
    for (const bool with_lock : {false, true}) {
      const auto m = metrics(count, true, with_lock);
      const bool ordered =
          m.title_y < m.volume_label_y && m.volume_label_y < m.volume_slider_y &&
          m.volume_slider_y < m.sound_lock_y && m.sound_lock_y < m.brightness_y &&
          m.brightness_y < m.power_y && m.power_y < m.status_y && m.status_y + kStatusH <= m.height;
      if (!ordered) {
        std::printf("[FAIL] 区块顺序/包含关系 (屏数=%d, 声音锁=%d)\n", count, with_lock ? 1 : 0);
        ++g_fail;
        all_ok = false;
        continue;
      }
      if (with_lock) {
        const bool meter_ok = m.sound_lock_y + kRowH <= m.meter_y &&
                              m.meter_y + kSoundLockBandBlockH <= m.meter_status_y &&
                              m.meter_status_y < m.brightness_y &&
                              m.meter_status_y + kSoundLockLineH <= m.height;
        if (!meter_ok) {
          std::printf("[FAIL] 声音锁表内顺序 (屏数=%d)\n", count);
          ++g_fail;
          all_ok = false;
        }
      }
    }
  }
  CHECK(all_ok, "各屏数/开关状态下区块顺序正确且都在面板内");
}

// 状态行折叠（3.9.4）：无文案时高度差恰为「区块间距 + 状态行高」，
// 且两者的**所有控件 y 完全相同** —— 文案出现/消失只让面板底边动，不让按钮跑。
void test_status_row_collapse() {
  bool diff_ok = true, same_rows_ok = true, tight_bottom_ok = true;
  for (const int count : {0, 1, 2, 3, 4, 8}) {
    const auto with = metrics(count, true);
    const auto without = metrics(count, false);

    if (with.height - without.height != kBlockGap + kStatusH) diff_ok = false;
    if (without.title_y != with.title_y || without.volume_label_y != with.volume_label_y ||
        without.volume_slider_y != with.volume_slider_y ||
        without.brightness_y != with.brightness_y || without.power_y != with.power_y ||
        without.status_y != with.status_y || without.rows != with.rows) {
      same_rows_ok = false;
    }
    // 无文案：最后一行（电源行）的下沿 + 底内边距就是面板底边（底部不挂空白）。
    if (without.power_y + kRowH + kPanelPad != without.height) tight_bottom_ok = false;
    if (with.height < without.height) diff_ok = false;
  }
  CHECK(diff_ok, "有/无状态文案的高度差恰为区块间距 + 状态行高");
  CHECK(same_rows_ok, "状态行是否占位不影响任何控件的 y 与行数");
  CHECK(tight_bottom_ok, "无文案时底边 = 电源行下沿 + 底内边距");
}

// 相邻亮度行不重叠，最后一行整体落在电源行之上。
void test_brightness_rows_no_overlap() {
  const auto m = metrics(4, true);
  bool ok = true;
  for (int i = 1; i < m.rows; ++i) {
    const float prev_bottom = brightness_row_y(m, i - 1) + kRowH;
    if (brightness_row_y(m, i) < prev_bottom) ok = false;
  }
  CHECK(ok, "相邻亮度行不重叠");
  const float last_bottom = brightness_row_y(m, m.rows - 1) + kRowH;
  CHECK(last_bottom <= m.power_y, "最后一行亮度在电源行之上");
  CHECK(brightness_row_y(m, 0) == m.brightness_y, "第 0 行即亮度区起点");
}

// 滑块行三段几何：都落在内容区内，且滑块非负、不与屏名/读数重叠。
void test_slider_row_geometry() {
  const auto m = metrics(2, true);

  const auto plain = slider_row(m, m.volume_slider_y, false);
  CHECK(plain.label.w == 0, "无屏名时标签列宽为 0");
  CHECK(plain.slider.x == m.content_x, "无屏名时滑块顶到左内边距");
  CHECK(plain.slider.w > 0, "音量滑块宽度为正");
  CHECK(plain.slider.x + plain.slider.w + kInnerGap <= plain.value.x, "音量滑块不与读数重叠");
  CHECK(plain.value.x + plain.value.w == m.content_x + m.content_w, "读数右对齐到内容区右缘");

  const auto named = slider_row(m, m.brightness_y, true);
  CHECK(named.label.x == m.content_x, "屏名列贴着左内边距");
  CHECK(named.label.w == kNameW, "屏名列宽度固定");
  CHECK(named.slider.x == m.content_x + kNameW + kInnerGap, "滑块排在屏名之后");
  CHECK(named.slider.w > 0, "亮度滑块宽度为正");
  CHECK(named.slider.x + named.slider.w + kInnerGap <= named.value.x, "亮度滑块不与读数重叠");
  CHECK(named.value.x + named.value.w == m.content_x + m.content_w, "亮度读数右对齐");
  CHECK(named.slider.h == kRowH && named.value.h == kRowH, "行高一致");
}

// 电源行三个按钮（3.23.0 起：息屏 / 截图 / 退出）等宽、铺满内容区且不重叠。
void test_power_buttons() {
  const auto m = metrics(1, true);
  const auto a = power_button(m, 0);
  const auto b = power_button(m, 1);
  const auto c = power_button(m, 2);
  CHECK(kPowerButtonCount == 3, "电源行三格");
  CHECK(a.w == b.w && b.w == c.w, "三个按钮等宽");
  CHECK(a.x == m.content_x, "第一个按钮贴左");
  CHECK(b.x > a.x && c.x > b.x, "按钮从左到右排列");
  CHECK(c.x + c.w == m.content_x + m.content_w, "最后一个按钮贴右");
  CHECK(a.x + a.w <= b.x && b.x + b.w <= c.x, "三个按钮不重叠");
  CHECK(a.y == m.power_y && a.h == kRowH, "按钮落在电源行");
  // 最小面板宽度下仍要放得下「截图」两个字 + 图标（~22px 图标 + 两个字 ≈ 56px）。
  CHECK(a.w >= 56.0f, "三格在最小宽度下仍够放图标 + 两个汉字");
}

// 声音锁区（面板版）：开关行常驻并紧跟音量；开启后追加**三条平行条** + 每条读数 + 状态。
// 位置在屏幕亮度进度条**之上**（用户明确要求），因此开关一开一关只推动它下面的亮度与电源行，
// 上面的标题 / 音量区一动不动。
void test_sound_lock_block() {
  const auto off = metrics(2, true, false);
  const auto on = metrics(2, true, true);
  CHECK(on.with_sound_lock && !off.with_sound_lock, "with_sound_lock 如实反映开关状态");
  CHECK(on.height == off.height + kSoundLockExtraH, "开启后恰好变高「条 + 读数行 + 状态行」");

  // 上面的控件不动（含开关行本身）。
  CHECK(off.title_y == on.title_y && off.volume_label_y == on.volume_label_y &&
            off.volume_slider_y == on.volume_slider_y && off.sound_lock_y == on.sound_lock_y,
        "声音锁开关不移动标题与音量区的 y");
  // 下面的控件按固定增量整体下移（亮度在它下面 —— 用户要求的顺序）。
  CHECK(on.brightness_y == off.brightness_y + kSoundLockExtraH, "屏幕亮度被推到条之下");
  CHECK(on.power_y == off.power_y + kSoundLockExtraH, "电源行整体下移同样的量");
  CHECK(off.meter_y == 0.0f && off.meter_status_y == 0.0f,
        "关闭时频段行与状态行不占位（y 为 0，不画也不命中）");

  CHECK(on.sound_lock_y < on.brightness_y, "声音锁排在屏幕亮度之上");
  CHECK(on.meter_y >= on.sound_lock_y + kRowH, "三条频段行排在开关行之下");
  CHECK(on.meter_status_y >= on.meter_y + kSoundLockBandBlockH, "状态行在三条之下");
  CHECK(on.meter_status_y + kSoundLockLineH <= on.height, "状态行整体落在面板内");

  // 三条频段行：每行 =「低频」+ 进度条 + 右端读数，自上而下等距排列。
  const auto boxes = sound_lock_boxes(on);
  CHECK(boxes.group.x == on.content_x && boxes.group.w == on.content_w &&
            boxes.group.h == kSoundLockBandBlockH,
        "频段块横跨内容宽、高度即三条行的高度");
  bool rows_ok = true, aligned_ok = true, geom_ok = true, narrow_ok = true;
  for (int i = 0; i < kSoundLockBandCount; ++i) {
    const SoundLockBandRow& r = boxes.rows[i];
    const float expected_y =
        on.meter_y + static_cast<float>(i) * (kSoundLockBandRowH + kSoundLockBandRowGap);
    if (r.label.y < expected_y - 0.01f || r.label.y > expected_y + 0.01f) rows_ok = false;
    if (i > 0 && r.label.y < boxes.rows[i - 1].label.y + kSoundLockBandRowH) rows_ok = false;
    // 三行的条 x/w 完全相同 → 三条红线对齐成一列、拖任意一行都按同一把尺。
    if (r.bar.x != boxes.bar.x || r.bar.w != boxes.bar.w) aligned_ok = false;
    if (!(r.bar.w > 0.0f) || !(r.bar.w <= kSoundLockBarMaxW)) narrow_ok = false;
    if (r.label.x != on.content_x || r.label.w != kSoundLockNameW) geom_ok = false;
    if (r.bar.x < r.label.x + r.label.w) geom_ok = false;
    if (r.value.x < r.bar.x + r.bar.w) geom_ok = false;
    if (r.value.x + r.value.w > on.content_x + on.content_w + 0.01f) geom_ok = false;
    if (r.bar.y < r.label.y || r.bar.y + r.bar.h > r.label.y + kSoundLockBandRowH) geom_ok = false;
  }
  CHECK(rows_ok, "三条频段行自上而下等距排列、互不重叠");
  CHECK(aligned_ok, "三行的条 x/w 完全相同");
  CHECK(geom_ok, "每行都是「标签 → 条 → 读数」且都在内容区内");
  CHECK(narrow_ok, "条宽受封顶（面板里自然更窄）");

  // 拖动热区覆盖三条条所在的一列，且在面板内；开关贴右缘且在本行内垂直居中。
  const auto hit = boxes.limit_hit;
  CHECK(hit.h > kSoundLockBandBlockH && hit.x == boxes.bar.x && hit.w == boxes.bar.w,
        "门限热区覆盖三条条所在的一列");
  CHECK(hit.y >= on.sound_lock_y + kRowH, "热区不越到开关行上");
  CHECK(hit.y + hit.h <= on.height, "热区整体落在面板内");
  const auto sw = sound_lock_switch(on, 40.0f, 20.0f);
  CHECK(sw.x + sw.w == on.content_x + on.content_w, "声音锁开关贴右缘");
  CHECK(sw.y > on.sound_lock_y && sw.y + sw.h <= on.sound_lock_y + kRowH,
        "开关在开关行内垂直居中且不越界");

  // 状态行折叠不变量在开启声音锁时同样成立（with_status 仍只影响 height）。
  CHECK(metrics(2, true, true).height - metrics(2, false, true).height == kBlockGap + kStatusH,
        "开启声音锁时状态行的折叠高度差不变");
}

// 「更多 ⋯」与静音开关贴右缘，且能放进对应行。
void test_title_and_mute_boxes() {
  const auto m = metrics(1, true);
  const auto more = more_button(m, 76.0f);
  CHECK(more.x + more.w == m.content_x + m.content_w, "更多按钮贴右缘");
  CHECK(more.y == m.title_y && more.h == kRowH, "更多按钮在标题行");
  CHECK(more.x > m.content_x, "更多按钮不越过左内边距");

  const auto sw = mute_switch(m, 40.0f, 20.0f);
  CHECK(sw.x + sw.w == m.content_x + m.content_w, "静音开关贴右缘");
  CHECK(sw.y > m.volume_label_y, "开关在标签行内垂直居中（上边距不为 0）");
  CHECK(sw.y + sw.h <= m.volume_label_y + kRowH, "开关不超出标签行");
}

}  // namespace

int main() {
  test_brightness_rows();
  test_height_monotonic();
  test_block_order();
  test_status_row_collapse();
  test_brightness_rows_no_overlap();
  test_slider_row_geometry();
  test_power_buttons();
  test_sound_lock_block();
  test_title_and_mute_boxes();
  if (g_fail == 0) {
    std::printf("\n全部快捷面板布局测试通过\n");
    return 0;
  }
  std::printf("\n%d 项快捷面板布局测试失败\n", g_fail);
  return 1;
}
