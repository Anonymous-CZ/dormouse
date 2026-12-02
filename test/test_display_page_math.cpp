// 单元测试：显示与音量页的行布局与行状态纯函数（gui/display_page_math.h）。
//
// 覆盖点：
//   1) 行数封顶（负数按 0）与两张卡片的高度单调性、行不重叠；
//   2) 行几何：名称/滑块/读数/开关四段互不重叠，卡片过窄时滑块宽度不为负；
//   3) 软件音量行的取值三级优先（拖动 → 在途下发 → 真值）；
//   3b) 声音锁的响应速度档位行 / 自定义滑块：位置在门限红线之下、展开只向下延伸；
//   3c) 声音锁的峰值灵敏度档位行与代价提示行：位置在响应速度块之下、与响应速度行对齐、
//       展开自定义只把它整体下移；
//   4) 真值合并：按 (pid, session_id) 保留在途意图与拖动值，新会话追加、消失的移除；
//   5) 逐屏亮度行状态按 monitor index 迁移；
//   6) 会话排序与名字比较（系统声音恒最后）；
//   7) 屏幕信息展开块（3.18.0）：高度只由屏数决定、旧调用逐字不变、行不与亮度区重叠、
//      屏数封顶、按index 配对亮度行、物理尺寸的「未知」降级；
//   8) 闲置检测卡片（3.19.0）：高度恒定、动作格数与 idle_watch_math::kActionCount 同源、
//      两行输入与状态行、开销说明行互不重叠。
//
// 这些错误的表现都很「软」：滑块抽搐一下、拖到一半行换人、卡片底部被裁掉半行，
// 在离屏截图上基本看不出来，只能靠断言钉死。
#include <cstdio>
#include <string>
#include <vector>

#include "gui/display_page_math.h"
#include "volume.h"

namespace {

int g_fail = 0;

#define CHECK(cond, name)              \
  do {                                 \
    if (cond) {                        \
      std::printf("[PASS] %s\n", name); \
    } else {                           \
      std::printf("[FAIL] %s\n", name); \
      ++g_fail;                        \
    }                                  \
  } while (0)

using namespace gui::display_page_math;

volume::SessionInfo session(uint32_t pid, const std::string& id, const std::string& name,
                            int volume, bool muted, bool system_sounds = false) {
  volume::SessionInfo info;
  info.pid = pid;
  info.session_id = id;
  info.name = name;
  info.volume = volume;
  info.muted = muted;
  info.system_sounds = system_sounds;
  return info;
}

display::MonitorBrightness monitor(int index, const std::string& name) {
  display::MonitorBrightness m;
  m.index = index;
  m.name = name;
  m.level = 50;
  m.method = "ddc";
  return m;
}

bool same_box(const Box& a, const Box& b) {
  return a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h;
}

// ── 1. 行数封顶 ──
void test_row_caps() {
  CHECK(session_rows(0) == 0, "0 个会话不占行（改用空态提示行）");
  CHECK(session_rows(1) == 1, "1 个会话一行");
  CHECK(session_rows(kMaxSessionRows) == kMaxSessionRows, "达到上限即为上限");
  CHECK(session_rows(kMaxSessionRows + 5) == kMaxSessionRows, "超出上限封顶");
  CHECK(session_rows(-3) == 0, "负数按 0 处理（不让负行数进入高度累加）");

  CHECK(brightness_rows(0) == 0, "0 块屏不占滑块行");
  CHECK(brightness_rows(2) == 2, "2 块屏两行");
  CHECK(brightness_rows(100) == kMaxBrightnessRows, "屏数超限封顶");
  CHECK(brightness_rows(-1) == 0, "负数屏数按 0");
}

// ── 2. 音量卡片高度与行 y ──
void test_volume_card() {
  // 声音锁开关行是**常驻**的（默认关闭也要看得见），因此收起态比改版前高一行 ——
  // 这是刻意的：找不到开关的功能等于不存在。
  CHECK(kSoundLockRowY >= kVolumeCardClosedH, "声音锁开关行排在主音量区之下");
  CHECK(volume_fixed_bottom(false) == kSoundLockRowY + kSoundLockRowH,
        "关闭声音锁时固定区底部 = 开关行下沿");
  CHECK(volume_fixed_bottom(true) == volume_fixed_bottom(false) + kSoundLockExtraH,
        "开启声音锁时固定区恰好多出「表 + 频段名 + 状态行」的高度");

  const auto closed = volume_card(false, 5);
  CHECK(closed.height == volume_fixed_bottom(false) + kCardPad, "收起态高度 = 固定区底部 + 底内边距");
  CHECK(closed.rows == 0, "收起态不占会话行");

  const auto empty = volume_card(true, 0);
  CHECK(empty.rows == 0 && empty.overflow == 0, "无会话时没有行也没有溢出提示");
  CHECK(empty.height > closed.height, "展开后即使空列表也要给一行空态文案");
  CHECK(empty.height == volume_fixed_bottom(false) + kBlockGap + kHintLineH + kCardPad,
        "空态高度 = 固定区底 + 区块间距 + 提示行 + 底内边距");

  const auto one = volume_card(true, 1);
  const auto three = volume_card(true, 3);
  if (one.height < three.height) {
    std::printf("[PASS] 会话行更多时卡片更高\n");
  } else {
    std::printf("[FAIL] 会话行更多时卡片更高\n");
    ++g_fail;
  }

  const auto over = volume_card(true, kMaxSessionRows + 3);
  CHECK(over.rows == kMaxSessionRows && over.overflow == 3, "超限时列出上限条数并给出溢出计数");
  CHECK(over.height == volume_card(true, kMaxSessionRows).height + kRowGap + kHintLineH,
        "溢出计数行占一行高度");
  CHECK(volume_card(true, 100).height == over.height, "会话再多高度也不再增长");

  // 收起/展开与行数都不影响标题、主音量行、说明行的 y（它们不该跟着列表动）。
  CHECK(closed.header_y == three.header_y && closed.slider_y == three.slider_y &&
            closed.hint_y == three.hint_y,
        "会话行数不影响主音量区的 y");

  // 相邻行不重叠，最后一行整体落在卡片底边之内。
  bool no_overlap = true;
  for (int i = 1; i < three.rows; ++i) {
    if (volume_session_row_y(three, i) < volume_session_row_y(three, i - 1) + kRowH) {
      no_overlap = false;
    }
  }
  CHECK(no_overlap, "相邻会话行不重叠");
  CHECK(volume_session_row_y(three, 0) == three.list_y, "第 0 行即列表起点");
  CHECK(three.list_y >= closed.hint_y + kHintLineH, "会话列表排在主音量说明行之下");
  CHECK(volume_session_row_y(three, three.rows - 1) + kRowH <= three.height, "最后一行在卡片内");
}

// ── 2b. 声音锁区：高度、行序、三条「标签 + 进度条 + 读数」行、门限红线换算 ──
void test_sound_lock_section() {
  const auto off = volume_card(false, 0, false);
  const auto on = volume_card(false, 0, true);
  CHECK(on.lock_on && !off.lock_on, "lock_on 如实反映开关状态");
  CHECK(on.height == off.height + kSoundLockExtraH, "开启后卡片恰好变高一个声音锁区");

  // 开关不能推动任何既有控件：主音量区的三个 y 与开关行自身都不动。
  CHECK(on.header_y == off.header_y && on.slider_y == off.slider_y && on.hint_y == off.hint_y,
        "开关声音锁不移动主音量区");
  CHECK(on.lock_y == off.lock_y, "开关行位置与开启状态无关");
  CHECK(off.band_y == 0.0f && off.lock_hint_y == 0.0f,
        "关闭时三条频段行与提示行不占位（y 为 0，不画也不注册命中）");

  // 开启后自上而下：三条频段行 → 状态行，互不重叠且都在卡片内。
  CHECK(on.band_y >= on.lock_y + kSoundLockRowH, "第一条频段行排在开关行之下");
  CHECK(on.lock_hint_y >= on.band_y + kSoundLockBandBlockH, "状态行排在三条之下");
  CHECK(on.lock_hint_y + kSoundLockHintH <= on.height, "状态行整体落在卡片内");

  // 展开的会话列表必须排在声音锁区之下（排在上面会被表盖住）。
  const auto expanded_on = volume_card(true, 2, true);
  CHECK(expanded_on.list_y >= on.lock_hint_y + kSoundLockHintH, "会话列表排在声音锁区之下");

  // 三条频段行：每行 =「低频」+ 进度条 + 右端读数，自上而下等距排列。
  constexpr float kX = 24.0f;
  constexpr float kW = 672.0f;
  constexpr float kCardY = 300.0f;
  const auto lay = sound_lock_layout(kX, kW, kCardY, on);
  // 条必须落在卡片内（绝对坐标 = 卡片顶边 + 卡片内相对 y）。漏加 card_y 的经典症状是
  // 「条被画到页面原点、正好压在主音量滑块上」，离屏截图能拍到但断言不看就一定漏。
  CHECK(lay.rows[0].label.y == kCardY + on.band_y, "首行叠加了卡片顶边偏移");
  CHECK(lay.rows[0].label.y >= kCardY + on.lock_y + kSoundLockRowH, "行画在开关行之下（卡片坐标系）");

  bool rows_ok = true, aligned_ok = true, geom_ok = true, narrow_ok = true;
  for (int i = 0; i < kSoundLockBandCount; ++i) {
    const SoundLockBandRow& r = lay.rows[i];
    const float expected_y =
        kCardY + on.band_y + static_cast<float>(i) * (kSoundLockBandRowH + kSoundLockBandRowGap);
    if (r.label.y < expected_y - 0.01f || r.label.y > expected_y + 0.01f) rows_ok = false;
    if (i > 0 && r.label.y < lay.rows[i - 1].label.y + kSoundLockBandRowH) rows_ok = false;
    // 三行的条 x/w 完全相同 —— 这是「三条红线对齐成一列」与「拖任意一行都按同一把尺」的依据。
    if (r.bar.x != lay.bar.x || r.bar.w != lay.bar.w) aligned_ok = false;
    if (!(r.bar.w > 0.0f) || !(r.bar.w <= kSoundLockBarMaxW)) narrow_ok = false;
    if (r.label.x != kX || r.label.w != kSoundLockNameW) geom_ok = false;
    if (r.bar.x < r.label.x + r.label.w) geom_ok = false;
    if (r.value.x < r.bar.x + r.bar.w) geom_ok = false;  // 读数排在条之后，不压条
    if (r.bar.y < r.label.y || r.bar.y + r.bar.h > r.label.y + kSoundLockBandRowH) {
      geom_ok = false;  // 条在行内
    }
  }
  CHECK(rows_ok, "三条频段行自上而下等距排列、互不重叠");
  CHECK(aligned_ok, "三行的条 x/w 完全相同（三条红线因此对齐成一列）");
  CHECK(geom_ok, "每行都是「标签 → 条 → 读数」且都在行内");
  CHECK(narrow_ok, "条宽受 kSoundLockBarMaxW 封顶（窗口拉宽也不会变成一条长线）");
  CHECK(lay.limit_hit.h > kSoundLockBandBlockH && lay.limit_hit.x == lay.bar.x &&
            lay.limit_hit.w == lay.bar.w,
        "门限拖动热区覆盖三条条所在的一列");

  const auto lay_off = sound_lock_layout(kX, kW, kCardY, off);
  CHECK(lay_off.bar.w == 0.0f && lay_off.rows[0].bar.w == 0.0f, "关闭时布局为空（不画也不命中）");

  // 门限红线换算（三条共用一条尺度）：50% 落在条中点、100% 贴右缘内侧、往返一致。
  const Box bar = lay.bar;
  CHECK(sound_lock_math::limit_line_x(bar.x, bar.w, 100) ==
            bar.x + bar.w - sound_lock_math::kLimitLineW * 0.5f,
        "100% 时红线中心贴条右缘内侧");
  const float mid = sound_lock_math::limit_line_x(bar.x, bar.w, 50);
  CHECK(mid > bar.x + bar.w * 0.5f - 0.01f && mid < bar.x + bar.w * 0.5f + 0.01f,
        "50% 时红线落在条中点");
  CHECK(sound_lock_math::limit_percent_from_x(mid, bar.x, bar.w) == 50,
        "红线像素 → 百分比往返一致");
  // 门限有下限（0 会把整个系统压成静音），所以 0% 会被规范化到 kMinLimitPercent。
  CHECK(sound_lock_math::limit_line_x(bar.x, bar.w, 0) ==
            sound_lock_math::limit_line_x(bar.x, bar.w, sound_lock_math::kMinLimitPercent),
        "0% 被规范化到下限（不会真的把门限拖到 0）");
  CHECK(sound_lock_math::limit_line_x(bar.x, bar.w, sound_lock_math::kMinLimitPercent) >
            bar.x + sound_lock_math::kLimitLineW * 0.5f,
        "下限的红线在条内（不会贴在边上）");
  CHECK(sound_lock_math::limit_percent_from_x(bar.x, bar.x, bar.w) ==
            sound_lock_math::kMinLimitPercent,
        "按到条最左端 → 规范化到下限");
  CHECK(sound_lock_math::limit_percent_from_x(bar.x + bar.w + 100.0f, bar.x, bar.w) == 100,
        "越界右钳到 100%");
  CHECK(sound_lock_math::limit_percent_from_x(bar.x, bar.x, 0.0f) ==
            sound_lock_math::kMinLimitPercent,
        "零宽条退化到下限（不除零）");
}

// ── 2c. 响应速度档位行与自定义滑块（3.15.2）──
//
// 这一块是「用户自己选压低 / 恢复快慢」的入口。要钉死的是三条容易悄悄坏掉的约定：
//   1) 档位行排在三条频段行与状态行**之下** —— 切档位、展开自定义都不能挪动门限红线
//      （红线正在被拖时被挪走，是显示页历史上被反复投诉的问题）；
//   2) 两个自定义滑块只在「自定义」档展开，且展开只向下延伸（不挤压上面任何一行）；
//   3) 卡片高度只由「开关 + 是否展开自定义 + 会话行数」决定，与实时电平无关。
void test_sound_lock_speed_section() {
  const auto off = volume_card(false, 0, false);
  const auto on = volume_card(false, 0, true);
  const auto custom = volume_card(false, 0, true, true);

  CHECK(on.speed_y >= on.lock_hint_y + kSoundLockHintH, "档位行排在状态行之下、不重叠");
  CHECK(on.lock_hint_y + kSoundLockHintH <= on.speed_y, "带宽状态行不会压到档位行");
  CHECK(custom.speed_y == on.speed_y, "展开自定义不移动档位行");
  CHECK(custom.band_y == on.band_y && custom.lock_hint_y == on.lock_hint_y,
        "展开自定义不移动频段行与状态行（门限红线因此纹丝不动）");
  CHECK(custom.lock_y == on.lock_y, "展开自定义不移动开关行");

  CHECK(!on.custom_open && on.custom_y == 0.0f,
        "非自定义档不展开滑块行（y 为 0：不画也不注册命中）");
  CHECK(custom.custom_open, "custom_open 如实反映展开状态");
  CHECK(custom.custom_y > custom.speed_y, "自定义滑块块排在档位行之下");
  CHECK(custom.height == on.height + kSoundLockCustomBlockH, "展开自定义恰好向下多出一个块");
  CHECK(custom.height == volume_fixed_bottom(true, true) + kCardPad,
        "自定义展开态高度 = 固定区底部 + 底内边距");
  CHECK(volume_fixed_bottom(true, true) == volume_fixed_bottom(true, false) + kSoundLockCustomBlockH,
        "自定义展开只给固定区底部加一个块的高度");
  CHECK(off.speed_y == 0.0f && off.custom_y == 0.0f, "关闭声音锁时档位行与自定义行都不占位");
  CHECK(on.speed_y + kSoundLockSpeedRowH <= on.height, "档位行整体落在卡片内");
  CHECK(custom.custom_y + 2.0f * kSoundLockSpeedRowH + kRowGap <= custom.height,
        "两条自定义滑块整体落在卡片内");

  // 几何：档位行 =「响应速度」+ 四格分段控件；自定义 = 两条滑块行。
  // 宽度取**最小窗口**下的卡片内容宽（kMinW 760 − 侧栏 240 − 两侧 24 − 卡片内边距 32 = 440），
  // 四格必须仍然放得下 —— 放不下就会被卡片裁掉半格，而离屏截图（默认 960 宽）看不出来。
  constexpr float kX = 24.0f;
  constexpr float kW = 440.0f;
  constexpr float kCardY = 300.0f;
  const auto lay = sound_lock_layout(kX, kW, kCardY, custom);
  CHECK(lay.speed_label.y == kCardY + custom.speed_y, "档位行叠加了卡片顶边偏移");
  CHECK(lay.speed_label.w == kSoundLockSpeedLabelW, "档位行名称列定宽");
  CHECK(lay.speed_seg.x >= lay.speed_label.x + lay.speed_label.w, "分段控件排在名称列之后");
  CHECK(lay.speed_seg.w == kSoundLockSpeedSegW, "分段控件整块宽度 = 每格宽 × 格数");
  CHECK(lay.speed_seg.h == kSoundLockSpeedRowH, "档位行高与其它控件一致");

  bool cells_ok = true, cells_fit = true;
  for (int i = 0; i < kSoundLockSpeedCells; ++i) {
    if (lay.speed_cells[i].x != lay.speed_seg.x + static_cast<float>(i) * kSoundLockSpeedCellW) {
      cells_ok = false;
    }
    if (i > 0 && lay.speed_cells[i].x < lay.speed_cells[i - 1].x + lay.speed_cells[i - 1].w) {
      cells_ok = false;
    }
    if (lay.speed_cells[i].x + lay.speed_cells[i].w > kX + kW + 0.01f) cells_fit = false;
  }
  CHECK(cells_ok, "四格等宽排列、互不重叠");
  CHECK(cells_fit, "最小窗口宽度下四格仍放得下（不被卡片裁掉）");
  CHECK(kSoundLockSpeedCells == sound_lock_math::kResponsePresetCount,
        "格数与档位数必须一致（少一格就有一个档位点不到）");

  CHECK(lay.custom_open, "布局如实反映自定义展开");
  CHECK(lay.custom[0].label.y == kCardY + custom.custom_y, "第一条自定义滑块叠加了卡片顶边偏移");
  CHECK(lay.custom[0].label.y >= lay.speed_seg.y + lay.speed_seg.h, "自定义滑块排在档位行之下");
  CHECK(lay.custom[1].label.y >= lay.custom[0].label.y + kSoundLockSpeedRowH,
        "两条自定义滑块不重叠");
  CHECK(lay.custom[0].slider.x == lay.custom[1].slider.x, "两条滑块左缘一致（视觉对齐）");
  CHECK(lay.custom[0].slider.w > 0.0f && lay.custom[1].slider.w > 0.0f, "自定义滑块宽度为正");
  CHECK(lay.custom[0].value.x >= lay.custom[0].slider.x + lay.custom[0].slider.w,
        "读数排在滑块之后（不压滑块）");
  CHECK(lay.custom[1].label.y + kSoundLockSpeedRowH <= kCardY + custom.height,
        "最后一条自定义滑块在卡片内");

  const auto lay_on = sound_lock_layout(kX, kW, kCardY, on);
  CHECK(lay_on.speed_seg.w == kSoundLockSpeedSegW, "非自定义档照旧画档位行（四格都在）");
  CHECK(lay_on.custom[0].label.y == 0.0f && lay_on.custom[0].slider.w == 0.0f,
        "非自定义档的自定义行是空的（不画也不命中）");
  const auto lay_off = sound_lock_layout(kX, kW, kCardY, off);
  CHECK(lay_off.speed_seg.w == 0.0f && lay_off.speed_label.w == 0.0f,
        "关闭声音锁时档位行整体为空（与三条频段行同一约定）");

  // 自定义滑块挤到极窄也不出负数宽度（负宽会被滑块绘制当成反向轨道）。
  const auto narrow = sound_lock_layout(kX, 10.0f, kCardY, custom);
  CHECK(narrow.custom[0].slider.w == 0.0f, "卡片过窄时自定义滑块宽度钳到 0");
}

// ── 2d. 峰值灵敏度档位行与代价提示行（3.15.3）──
//
// 这一块是「让时域真峰值参与限幅判定」的开关（激进档才真正逼近「瞬态不越线」）。
// 要钉死四条约定：
//   1) 档位行排在**响应速度行之下**（用户明确要求的位置），且在自定义档展开时让到
//      两条滑块之后 —— 两条滑块语义上从属于「响应速度」，插到它们中间会把从属关系割裂
//      （自定义未展开时两种排法视觉位置一致）；
//   2) 代价提示行紧随档位行之下、**恒占位不跳版**，高度计入卡片（否则会被卡片裁掉）；
//   3) 与响应速度行同列宽 / 同左缘 / 同格宽，最小窗口（kW = 440）下四格仍放得下；
//   4) 关闭声音锁时整行为空（y 为 0：不画也不注册命中）。
void test_sound_lock_peak_section() {
  const auto off = volume_card(false, 0, false);
  const auto on = volume_card(false, 0, true);
  const auto custom = volume_card(false, 0, true, true);

  CHECK(on.height == off.height + kSoundLockExtraH, "峰值灵敏度块计入「开启后多出来的高度」");
  CHECK(off.peak_y == 0.0f && off.peak_hint_y == 0.0f, "关闭声音锁时档位行与提示行都不占位");

  // 行序：响应速度行 → 峰值灵敏度行 → 代价提示行。
  CHECK(on.peak_y > on.speed_y && on.peak_y >= on.speed_y + kSoundLockSpeedRowH,
        "峰值灵敏度排在响应速度行之下、不重叠");
  CHECK(on.peak_hint_y == on.peak_y + kSoundLockPeakRowH + kSoundLockPeakHintGap,
        "代价提示紧随档位行之下（固定间距）");
  CHECK(on.peak_hint_y + kSoundLockPeakHintH <= on.height, "代价提示行整体落在卡片内");
  CHECK(on.height == volume_fixed_bottom(true, false) + kCardPad,
        "固定区底部与提示行下缘同源（不会留白，也不会把提示行裁掉）");

  // 展开自定义：峰值行（含提示行）让到两条滑块之后，其余一行都不动。
  CHECK(custom.peak_y >= custom.custom_y + 2.0f * kSoundLockSpeedRowH + kRowGap,
        "峰值灵敏度排在两条自定义滑块之下（不割裂「响应速度 ↔ 它的滑块」的从属关系）");
  CHECK(custom.peak_hint_y == on.peak_hint_y + kSoundLockCustomBlockH,
        "展开自定义把档位行与提示行整体下移一个块");
  CHECK(custom.speed_y == on.speed_y && custom.peak_y - on.peak_y == kSoundLockCustomBlockH,
        "下移量恰好等于自定义块高（提示行因此不会溢出卡片）");
  CHECK(custom.peak_hint_y + kSoundLockPeakHintH <= custom.height,
        "展开自定义后提示行仍在卡片内");

  // 几何：与响应速度行同列宽 / 同左缘 / 同格宽；最小窗口下四格仍放得下。
  constexpr float kX = 24.0f;
  constexpr float kW = 440.0f;
  constexpr float kCardY = 300.0f;
  const auto lay = sound_lock_layout(kX, kW, kCardY, custom);
  CHECK(lay.peak_label.y == kCardY + custom.peak_y, "档位行叠加了卡片顶边偏移");
  CHECK(lay.peak_label.w == kSoundLockSpeedLabelW, "名称列与响应速度共用同一列宽");
  CHECK(lay.peak_seg.x == lay.speed_seg.x, "两行分段控件左缘对齐（视觉上成一列）");
  CHECK(lay.peak_seg.w == lay.speed_seg.w && lay.peak_seg.w == kSoundLockPeakSegW,
        "两行分段控件等宽（同格宽 × 同格数）");
  CHECK(lay.peak_seg.h == kSoundLockPeakRowH, "行高与其它控件一致");

  bool cells_ok = true, cells_fit = true;
  for (int i = 0; i < kSoundLockPeakCells; ++i) {
    if (lay.peak_cells[i].x != lay.peak_seg.x + static_cast<float>(i) * kSoundLockSpeedCellW) {
      cells_ok = false;
    }
    if (i > 0 && lay.peak_cells[i].x < lay.peak_cells[i - 1].x + lay.peak_cells[i - 1].w) {
      cells_ok = false;
    }
    if (lay.peak_cells[i].x + lay.peak_cells[i].w > kX + kW + 0.01f) cells_fit = false;
  }
  CHECK(cells_ok, "四格等宽排列、互不重叠");
  CHECK(cells_fit, "最小窗口宽度下四格仍放得下（不被卡片裁掉）");
  CHECK(kSoundLockPeakCells == sound_lock_math::kPeakSenseCount,
        "格数与档位数必须一致（少一格就有一个档位点不到）");

  CHECK(lay.peak_hint.y == kCardY + custom.peak_hint_y, "提示行叠加了卡片顶边偏移");
  CHECK(lay.peak_hint.w == kW && lay.peak_hint.h == kSoundLockPeakHintH,
        "提示行占满内容宽（文案说的是整行档位的代价，不属于任何一格）");
  CHECK(lay.peak_hint.x == lay.peak_label.x, "提示行与档位行左缘对齐");

  const auto lay_off = sound_lock_layout(kX, kW, kCardY, off);
  CHECK(lay_off.peak_label.w == 0.0f && lay_off.peak_seg.w == 0.0f && lay_off.peak_hint.w == 0.0f,
        "关闭声音锁时整行为空（不画也不注册命中）");
}

// ── 3. 亮度卡片高度与行 y ──
void test_brightness_card() {
  const auto empty = brightness_card(0);
  CHECK(empty.rows == 0 && empty.overflow == 0, "0 块屏没有滑块行");
  CHECK(empty.height == kBrightnessFirstRowY + kHintLineH + kCardPad, "0 块屏只占一行提示");

  const auto one = brightness_card(1);
  const auto two = brightness_card(2);
  CHECK(one.rows == 1 && two.rows == 2, "屏数即行数");
  CHECK(one.height < two.height, "屏数更多时卡片更高");
  CHECK(one.height == kBrightnessFirstRowY + kRowH + kCardPad, "单屏高度 = 首行 + 行高 + 底内边距");

  const auto over = brightness_card(kMaxBrightnessRows + 2);
  CHECK(over.rows == kMaxBrightnessRows && over.overflow == 2, "超限时列出上限行数并给出溢出计数");
  CHECK(brightness_card(64).height == over.height, "屏数再多高度也不再增长");

  bool no_overlap = true;
  for (int i = 1; i < two.rows; ++i) {
    if (brightness_monitor_row_y(two, i) < brightness_monitor_row_y(two, i - 1) + kRowH) {
      no_overlap = false;
    }
  }
  CHECK(no_overlap, "相邻亮度行不重叠");
  CHECK(brightness_monitor_row_y(two, 0) == two.first_row_y, "第 0 行即首行 y");
  CHECK(brightness_monitor_row_y(two, two.rows - 1) + kRowH <= two.height, "最后一行在卡片内");
}

// ── 3b. 屏幕信息展开块（3.18.0）──
//
// 展开块最「软」的失败是采集结果晚到时卡片跳版：用户刚点开、信息还没回来，行数先塌成
// 0 再长出来，滚动位置与「刚才点的那块屏」全被晃没了。所以这里钉死「高度只由屏数决定」。
void test_brightness_info_block() {
  // 1) 未展开 = 旧行为：旧调用点（单参）保持逐字一致，info_monitor_count 也被忽略。
  const auto closed = brightness_card(2);
  const auto closed_explicit = brightness_card(2, false, 5);
  CHECK(closed.height == closed_explicit.height && closed.rows == closed_explicit.rows &&
            closed.first_row_y == closed_explicit.first_row_y,
        "未展开时与旧调用完全一致（info_monitor_count 不参与计算）");
  CHECK(closed.info_rows == 0 && closed.info_overflow == 0, "未展开时信息块不占行");

  // 2) 展开：高度只随屏数变化。
  const auto open1 = brightness_card(1, true, 1);
  const auto open2 = brightness_card(2, true, 2);
  CHECK(open1.info_rows == 1 && open2.info_rows == 2, "信息块按屏数列出");
  CHECK(open1.info_overflow == 0 && open2.info_overflow == 0, "未超限没有溢出计数");
  CHECK(open1.height > closed.height && open2.height > open1.height, "展开后卡片变高且随屏数增长");

  // 3) 行 y：首块屏即信息块起点，块与块之间递增，字段行按固定行高递增。
  CHECK(brightness_info_monitor_y(open2, 0) == open2.info_y, "第 0 块屏即信息块起点");
  CHECK(brightness_info_monitor_y(open2, 1) > brightness_info_monitor_y(open2, 0),
        "块与块之间向下递增");
  CHECK(brightness_info_field_y(open2, 0, 0) > brightness_info_monitor_y(open2, 0),
        "字段行排在块标题之下");
  bool field_step = true;
  for (int f = 1; f < kBrightnessInfoFieldRows; ++f) {
    if (brightness_info_field_y(open2, 0, f) - brightness_info_field_y(open2, 0, f - 1) !=
        kBrightnessInfoRowH) {
      field_step = false;
    }
  }
  CHECK(field_step, "同一块屏内字段行按固定行高递增");
  CHECK(brightness_info_field_y(open2, 1, 0) > brightness_info_field_y(open2, 0, kBrightnessInfoFieldRows - 1),
        "下一块屏排在上一块屏全部字段之下");

  // 5) 高度只由屏数决定：字段行数恒为 kBrightnessInfoFieldRows，入参也只喂屏数，
  //    因此「采集在途」与「已采到」算出的几何必然逐字相同 —— 这条是「不跳版」的全部要害。
  //    页面侧对应的责任是传 max(monitors.size(), monitor_info.size())：屏数在采集结果
  //    回来之前就已从 monitors 拿到，不会在展开瞬间塌成 0 行。
  CHECK(open2.info_y >= brightness_card(2, false, 0).height - kCardPad, "信息块起点在亮度区之下");

  // 6) 不与亮度区重叠：信息块起点必须在最后一条亮度行（或溢出提示行）之下。
  const auto over = brightness_card(kMaxBrightnessRows + 2, true, kMaxBrightnessRows + 2);
  const float bright_bottom =
      brightness_monitor_row_y(over, over.rows - 1) + kRowH + kRowGap + kHintLineH;
  CHECK(brightness_info_monitor_y(over, 0) >= bright_bottom, "信息块不压住亮度行与溢出提示");
  CHECK(brightness_info_monitor_y(open2, 0) >
            brightness_monitor_row_y(open2, open2.rows - 1) + kRowH,
        "常规屏数时信息块也在全部亮度行之下");

  // 7) 末行在卡片内（卡片底内边距之前）。
  const int last_block = open2.info_rows - 1;
  CHECK(brightness_info_field_y(open2, last_block, kBrightnessInfoFieldRows - 1) +
                kBrightnessInfoRowH <= open2.height,
        "最后一块屏的最后一行仍在卡片内");

  // 8) 封顶：超过上限的屏折叠成计数提示。
  const auto many = brightness_card(8, true, 8);
  CHECK(many.info_rows == kMaxBrightnessInfoMonitors && many.info_overflow == 8 - kMaxBrightnessInfoMonitors,
        "超过上限只列出上限块屏并给出溢出计数");
  CHECK(brightness_card(8, true, 64).height == many.height, "屏数再多信息块高度也不再增长");

  // 9) 一块屏都没有：退化成一行占位提示，不能出现负高度或零高度块。
  const auto none = brightness_card(0, true, 0);
  CHECK(none.info_rows == 0 && none.height > brightness_card(0, false, 0).height,
        "无显示器时展开块占一行提示且不塌陷");
  CHECK(brightness_card(0, true, -3).info_rows == 0, "负屏数按 0 处理");

  // 10) 屏幕信息与逐屏亮度按 index 配对（两份结果同一index 空间）。
  std::vector<display::MonitorBrightness> monitors;
  monitors.push_back(monitor(0, "DISPLAY1"));
  monitors.push_back(monitor(1, "DISPLAY2"));
  CHECK(brightness_at(monitors, 0) != nullptr && brightness_at(monitors, 0)->name == "DISPLAY1",
        "按 index 能取回对应的亮度行");
  CHECK(brightness_at(monitors, 1) != nullptr && brightness_at(monitors, 1)->name == "DISPLAY2",
        "多屏按 index 各自配对");
  CHECK(brightness_at(monitors, 2) == nullptr && brightness_at(monitors, -1) == nullptr,
        "取不到时返回空指针（调用方显示「未知」）");

  // 11) 物理尺寸的降级约定：0 表示未知，文案里必须能看出「未知」而不是「0 cm」。
  CHECK(monitor_size_text(0, 0) == "未知", "宽高都未知时显示「未知」");
  CHECK(monitor_size_text(60, 0) == "60 × 未知 cm", "只有宽时高度显示「未知」");
  CHECK(monitor_size_text(60, 34) == "60 × 34 cm", "宽高齐全时给出完整尺寸");
}

// ── 4. 行几何 ──
void test_row_geometry() {
  constexpr float kX = 24.0f;
  constexpr float kW = 672.0f;

  const auto bright = brightness_row(kX, kW, 100.0f);
  CHECK(bright.label.x == kX && bright.label.w == kNameW, "亮度行名称列贴左且定宽");
  CHECK(bright.slider.w > 0, "亮度行滑块宽度为正");
  CHECK(bright.label.x + bright.label.w + kInnerGap <= bright.slider.x, "滑块排在名称之后");
  CHECK(bright.slider.x + bright.slider.w + kInnerGap <= bright.value.x, "滑块不与读数重叠");
  CHECK(bright.value.x + bright.value.w == kX + kW, "读数右对齐到内容区右缘");
  CHECK(bright.trailing.w == 0, "亮度行没有尾部控件");
  CHECK(bright.slider.h == kRowH && bright.value.h == kRowH, "行高一致");

  const auto session_row_box = session_row(kX, kW, 130.0f);
  CHECK(session_row_box.trailing.w == kSwitchW, "会话行尾部是静音开关");
  CHECK(session_row_box.trailing.x + session_row_box.trailing.w == kX + kW, "开关贴右缘");
  CHECK(session_row_box.trailing.y > 130.0f &&
            session_row_box.trailing.y + session_row_box.trailing.h <= 130.0f + kRowH,
        "开关在本行内垂直居中且不越界");
  CHECK(session_row_box.value.x + session_row_box.value.w + kInnerGap <=
            session_row_box.trailing.x,
        "读数不与开关重叠");
  CHECK(session_row_box.slider.w > 0, "会话行滑块宽度为正");
  CHECK(session_row_box.slider.x + session_row_box.slider.w + kInnerGap <=
            session_row_box.value.x,
        "会话行滑块不与读数重叠");
  CHECK(session_row_box.slider.x == bright.slider.x, "两类行滑块左缘一致（视觉对齐）");

  // 卡片被压窄到极限时滑块宽度钳到 0 而不是负数（负数会被滑块绘制当成反向轨道）。
  const auto narrow = session_row(kX, 10.0f, 0.0f);
  CHECK(narrow.slider.w == 0.0f, "卡片过窄时滑块宽度钳到 0");
  CHECK(!same_box(narrow.slider, bright.slider), "窄行与宽行的几何确实不同（对照）");
}

// ── 5. 软件音量行的取值优先级 ──
void test_session_shown_precedence() {
  SessionRow row;
  row.info = session(100, "id-a", "app.exe", 40, false);

  CHECK(session_volume_shown(row) == 40, "无在途无拖动时显示真值");
  CHECK(!session_muted_shown(row), "无在途时静音跟真值");

  session_begin_volume(row, 7, 65);
  CHECK(session_volume_shown(row) == 65, "在途期间显示本地目标值（不被旧真值拉回）");

  row.drag_active = true;
  row.drag_value = 12;
  CHECK(session_volume_shown(row) == 12, "拖动中优先显示拖动值");

  // 拖动结束（松手后 drag 清掉、真正的下发在途意图接管）。
  row.drag_active = false;
  session_begin_volume(row, 8, 12);
  CHECK(session_volume_shown(row) == 12, "松手后由新的在途意图接管");

  session_settle(row, 8);
  CHECK(session_volume_shown(row) == 40, "结果回来后回到真值");
  session_begin_volume(row, 9, 90);
  session_settle(row, 8);
  CHECK(session_volume_shown(row) == 90, "更旧的结果不解锁在途意图");

  session_begin_mute(row, 10, true);
  CHECK(session_muted_shown(row), "静音在途期间显示目标状态");
  session_settle(row, 10);
  CHECK(!session_muted_shown(row), "静音结果回来后回到真值");
}

// ── 6. 会话真值合并 ──
void test_session_merge() {
  std::vector<SessionRow> rows;
  apply_session_truth(rows, {session(10, "a", "alpha.exe", 30, false),
                             session(20, "b", "beta.exe", 60, true)});
  CHECK(rows.size() == 2, "首轮真值填入两行");
  CHECK(rows[0].info.name == "alpha.exe" && rows[1].info.volume == 60, "顺序即真值顺序");

  // 用户在第二行上下发/拖动，此时来了一轮「产生于拖动之前」的刷新。
  session_begin_volume(rows[1], 3, 75);
  rows[1].drag_active = true;
  rows[1].drag_value = 80;
  const uint64_t seq = rows[1].volume_set.seq;

  apply_session_truth(rows, {session(10, "a", "alpha.exe", 30, false),
                             session(20, "b", "beta.exe", 55, true)});
  CHECK(rows.size() == 2, "同一会话不会被拆成多行");
  CHECK(rows[1].volume_set.active && rows[1].volume_set.seq == seq,
        "同一会话的在途意图跨刷新保留");
  CHECK(rows[1].drag_active && rows[1].drag_value == 80, "同一会话的拖动值跨刷新保留");
  CHECK(rows[1].info.volume == 55, "真值仍以本次枚举为准");

  // 会话消失 + 新会话出现。
  apply_session_truth(rows, {session(30, "c", "gamma.exe", 20, false)});
  CHECK(rows.size() == 1 && rows[0].info.name == "gamma.exe", "消失的会话被移除、新会话被追加");
  CHECK(!rows[0].volume_set.active, "新行的在途意图是干净的");

  // 同 pid 同进程的多条会话：按 session_id 区分，不能互相顶掉。
  apply_session_truth(rows, {session(77, "s1", "same.exe", 10, false),
                             session(77, "s2", "same.exe", 20, false)});
  CHECK(rows.size() == 2, "同一进程的两条会话各占一行");

  // 单条结果落地。
  apply_session_patch(rows, session(77, "s2", "same.exe", 20, true));
  CHECK(rows[1].info.muted, "单条结果按会话 id 命中对应的行");
  CHECK(rows[0].info.volume == 10, "单条结果不影响其它行");

  std::vector<SessionRow> appended;
  apply_session_patch(appended, session(5, "z", "zeta.exe", 44, false));
  CHECK(appended.size() == 1, "单条结果遇到未知会话时追加一行（而不是静默丢弃）");
}

// ── 7. 亮度行状态迁移 ──
void test_brightness_rows_align() {
  std::vector<BrightnessRow> rows;
  align_brightness_rows(rows, {monitor(0, "DISPLAY1"), monitor(1, "DISPLAY2")});
  CHECK(rows.size() == 2 && rows[0].monitor_index == 0 && rows[1].monitor_index == 1,
        "行状态按 monitors 顺序对齐");

  gui::display_intent::begin(rows[1].set, 4, 70, 1);
  rows[1].drag_active = true;
  rows[1].drag_value = 71;

  // 第一块屏被拔掉：原来第 1 块屏的行（含在途意图）必须跟着它的 index 走。
  align_brightness_rows(rows, {monitor(1, "DISPLAY2"), monitor(2, "DISPLAY3")});
  CHECK(rows.size() == 2, "屏列表变化后行状态数量跟随");
  CHECK(rows[0].monitor_index == 1 && rows[0].set.active && rows[0].drag_value == 71,
        "在途意图与拖动值随 monitor index 迁移，不会串到别的屏上");
  CHECK(rows[1].monitor_index == 2 && !rows[1].set.active, "新屏拿到干净的行状态");
  CHECK(brightness_row_of(rows, 2) == 1, "按 monitor index 能定位到行下标");

  align_brightness_rows(rows, {});
  CHECK(rows.empty(), "全部屏拔掉后行状态清空");
  CHECK(brightness_row_of(rows, 1) == -1, "不存在的屏返回 -1");
}

// ── 8. 会话排序与名字比较 ──
void test_session_order() {
  using volume::compare_name_no_case;
  CHECK(compare_name_no_case("abc", "ABC") == 0, "名字比较不区分大小写");
  CHECK(compare_name_no_case("alpha", "beta") < 0, "字典序升序");
  CHECK(compare_name_no_case("beta", "alpha") > 0, "字典序降序");
  CHECK(compare_name_no_case("app", "app.exe") < 0, "前缀更短者排前");

  std::vector<volume::SessionInfo> list = {session(0, "sys", "系统声音", 50, false, true),
                                           session(2, "b", "beta.exe", 50, false),
                                           session(1, "a", "Alpha.exe", 50, false)};
  std::sort(list.begin(), list.end(), volume::session_display_less);
  CHECK(list[0].name == "Alpha.exe", "大小写不同的名字按字典序排");
  CHECK(list[1].name == "beta.exe", "第二个按序");
  CHECK(list[2].system_sounds, "系统声音恒排最后");
}

// 闲置检测卡片：高度与各控件位置必须是常数 —— 数据在途、动作切换都不许跳版。
void test_idle_card_geometry() {
  const auto a = gui::display_page_math::idle_card(20.0f, 100.0f, 700.0f);
  const auto b = gui::display_page_math::idle_card(20.0f, 100.0f, 700.0f);
  CHECK(a.height == b.height && a.height == gui::display_page_math::idle_card_layout::kCardH,
        "卡片高度恒定");
  CHECK(a.segments.w ==
            a.segment_w * static_cast<float>(gui::display_page_math::idle_card_layout::kSegmentedCells),
        "动作格数与 idle_watch_math::kActionCount 同源");
  CHECK(a.minutes_apply.x + a.minutes_apply.w == 20.0f + 700.0f - 16.0f,
        "应用按钮贴右内边距");
  CHECK(a.minutes_input.x + a.minutes_input.w < a.minutes_apply.x, "输入框在按钮左侧且不重叠");
  CHECK(a.dim_input.y > a.minutes_input.y + a.minutes_input.h - 1.0f, "两行不重叠");
  CHECK(a.status_y > a.dim_apply.y + a.dim_apply.h, "状态行在两行之下");
  CHECK(a.status_y + 18.0f <= a.cost_y, "状态行与开销说明不重叠");
}

// 定时亮度卡片（3.22.0）：表单展开只向下长、切重复方式不跳版、列表行互不重叠且都在卡片内。
void test_bright_schedule_card() {
  constexpr float kX = 20.0f;
  constexpr float kW = 700.0f;
  constexpr float kPadX = gui::display_page_math::kCardPad;
  const float y = 100.0f;

  // 收起态：只有标题说明 + 列表（空态一行），不出现表单控件。
  const auto closed = gui::display_page_math::bright_schedule_card(kX, y, kW, 0, false);
  CHECK(closed.save.w == 0.0f && closed.time_input.w == 0.0f, "表单收起时表单控件不占位");
  CHECK(closed.new_button.x + closed.new_button.w == kX + kW - kPadX, "「新建」按钮贴右内边距");
  CHECK(closed.list_y > closed.subtitle_y, "列表在说明行之下");

  // 展开态：表单四行各控件互不重叠、列表整体下移（只向下长）。
  const auto opened = gui::display_page_math::bright_schedule_card(kX, y, kW, 0, true);
  CHECK(opened.height > closed.height, "展开表单后卡片只向下长高");
  CHECK(opened.list_y > closed.list_y, "列表随表单下移");
  CHECK(opened.time_input.x > opened.time_label.x &&
            opened.time_pick.x > opened.time_input.x + opened.time_input.w - 1.0f,
        "时刻输入框与「选择」按钮依次排列且不重叠");
  CHECK(opened.percent_input.x > opened.time_pick.x + opened.time_pick.w, "亮度在时刻之后");
  CHECK(opened.repeat_seg.w == opened.repeat_cell_w * 4.0f, "重复分段是 4 格");
  CHECK(opened.count_input.x > opened.repeat_seg.x + opened.repeat_seg.w - 1.0f,
        "重复次数在分段右侧");
  CHECK(opened.target.x > opened.count_input.x + opened.count_input.w - 1.0f, "目标屏在次数右侧");
  CHECK(opened.target.x + opened.target.w <= kX + kW - kPadX + 1.0f, "目标屏不越过右内边距");
  CHECK(opened.weekday_y > opened.repeat_seg.y + opened.repeat_seg.h - 1.0f, "执行日期在重复行之下");
  CHECK(opened.save.y > opened.weekday_y, "保存按钮在执行日期之下");
  CHECK(opened.save.x > opened.error_x && opened.error_w > 0.0f, "错误文案占按钮左侧的宽度");
  CHECK(opened.row_h > 0.0f && opened.rows == 0, "无计划时 rows 为 0（页面画空态）");

  // 列表：行距固定，最后一行完整落在卡片内（卡片高度把它算进去了）。
  const auto three = gui::display_page_math::bright_schedule_card(kX, y, kW, 3, false);
  CHECK(three.rows == 3, "三条计划列出三行（不折叠）");
  const auto second = gui::display_page_math::bright_schedule_row(kX + 16.0f, kW - 32.0f,
                                                                  three.list_y, three.row_h);
  const auto third = gui::display_page_math::bright_schedule_row(kX + 16.0f, kW - 32.0f,
                                                                 three.list_y + 2 * (three.row_h + 6.0f),
                                                                 three.row_h);
  CHECK(second.detail.w > 0.0f, "描述列宽度为正");
  CHECK(second.time.x + second.time.w <= second.detail.x, "时刻列与描述列不重叠");
  CHECK(second.detail.x + second.detail.w <= second.next.x, "描述列与下次执行列不重叠");
  CHECK(second.next.x + second.next.w <= second.action.x, "下次执行列与按钮不重叠");
  CHECK(second.action.x + second.action.w == kX + 16.0f + (kW - 32.0f), "行尾按钮贴右");
  CHECK(third.action.y + third.action.h <= y + three.height - 15.0f,
        "最后一行完整落在卡片内（高度按行数算足）");
}

}  // namespace

int main() {
  test_row_caps();
  test_volume_card();
  test_sound_lock_section();
  test_sound_lock_speed_section();
  test_sound_lock_peak_section();
  test_brightness_card();
  test_brightness_info_block();
  test_row_geometry();
  test_session_shown_precedence();
  test_session_merge();
  test_brightness_rows_align();
  test_session_order();
  test_idle_card_geometry();
  test_bright_schedule_card();
  if (g_fail == 0) {
    std::printf("\n全部显示页布局测试通过\n");
    return 0;
  }
  std::printf("\n%d 项显示页布局测试失败\n", g_fail);
  return 1;
}
