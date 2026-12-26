// 性能监控页（3.20.0）：实时读数条 → 占用前三（CPU / 内存 / 显卡） → 监控与预警设置
// → 传感器状态说明。
//
// 三条硬约束（本页最容易违反、也最容易查出问题的地方）：
//   1) **绘制帧里一次系统调用都不做**。采样在 metrics_host 的采样线程，结束进程在它的
//      结束线程；本页只读一份加锁快照。任何「顺手查一下进程名」都会把 WMI/驱动级延迟
//      带进绘制路径（参见 docs/display-control-feasibility.md 的性能红线）。
//   2) **不可得的指标一律显示 "--" 并在状态卡里写明原因**，不给近似值、不给 0 冒充。
//      这是本功能唯一的「诚实性」验收项：传感器缺项被悄悄补成数字，比缺项本身危险得多。
//   3) 内容会超出可视高度，因此 page_layout 是**已减去滚动偏移**的副本（只读），
//      返回值是内容底部，供 on_paint 计算滚动范围。滚出可视区的行不注册命中，
//      否则会在卡片外留下「看不见却能点」的死区。
#include "gui/pages.h"

#include <algorithm>
#include <string>
#include <vector>

#include "gui/commands.h"
#include "gui/edit_fields.h"
#include "gui/metrics_host.h"

namespace gui {

namespace {

constexpr float kPad = 16.0f;
constexpr float kRowH = 32.0f;
constexpr float kCardGap = 16.0f;
// 卡片标题的纵向槽位（16 号标题实际行高约 24，比 kRowH 矮 8）。
// 本页的「监控与预警」卡片是唯一「标题 + 控件」混排的卡片：首行控件紧贴标题往下排，
// 底部说明行也在同一个槽位体系里，因此卡片高度与 ry 初值都必须用它 —— 见卡片 3 的
// card_h 注释（漏算它卡片就比内容矮 8px）。
constexpr float kTitleH = kRowH - 8.0f;
constexpr float kNoteH = 20.0f;
constexpr float kGaugeH = 88.0f;
constexpr float kBtnW = 64.0f;
constexpr float kBtnH = 28.0f;
constexpr float kInputW = 72.0f;
// 阈值行的标签列宽。固定值 + 截断，保证长标签不会压到输入框上（见使用处的注释）。
constexpr float kThresholdLabelW = 208.0f;
constexpr int kGaugeCount = 6;

RectF row_rect(const Layout& l, float y, float h) { return RectF(l.x, y, l.w, h); }

// 行是否完整落在可视区内。页面可滚动，绘制有 GDI+ 裁剪而命中表没有：
// 滚出可视区的行若仍注册命中，就会在卡片外形成「看不见却能点」的死区。
//
// 判据必须取**视口**（fc.content_clip()，与 EDIT 子控件的 frame_visible 同一份），不能取
// page_layout：行的 y 已经是**含滚动偏移的窗口坐标**，而 page_layout.y + .h 这个「可视带底边」
// 等于「内容顶部 + 视口高度」—— 两者差着一个滚动量，于是这条判据实际等价于「内容里距顶部
// 超过一个视口高度的行一律不画」，与当前滚到哪儿无关。后果是页面下半部分的行在**任何滚动
// 位置**都画不出来（命中也不注册），而卡片底色与说明行没有这道判断、照常画出来。
// 3.20.1 之前性能监控页正是如此：「悬停任务栏图标显示占用」与「贴底占用悬浮条」两行
// （内容位置 640 以后）永远缺席，只剩下方那句说明文字孤零零落在卡片下边框上 ——
// 用户看到的就是「文字离上一行过远、掉进两张卡的缝里」。
bool row_visible(const FrameContext& fc, const RectF& row) {
  const RectF& view = fc.content_clip();
  return row.y >= view.y && row.y + row.h <= view.y + view.h;
}

// 卡片标题。
void draw_card_title(render::Canvas* canvas, const Palette& p, const RectF& card,
                     const std::string& title) {
  render::draw_text(*canvas, title, card.x + kPad, card.y + kPad, 2, p.text_primary);
}

// 说明行的**唯一出口**：一律按卡片可用宽度截断。
//
// 为什么必须收口：说明行是页面里唯一「长度随文案自由变化」的元素，而卡片宽度随窗口尺寸变。
// 不截断的后果是**文字越过卡片右边界**（离屏截图里一眼可见，用户直接报了这条 bug）；
// 而更麻烦的是它只在某些窗口宽度下出现 —— 按当前宽度手调文案「看起来修好了」，
// 用户把窗口拉窄一点又会越界。截断是唯一与宽度无关的做法。
void draw_note(render::Canvas* canvas, const std::string& text, const Palette& p,
               const RectF& card, float y) {
  // 再留 6px 余量（`kNoteSlack`）：measure_text 与 draw_text 现在用的是同一条渲染提示，
  // 但两者仍分处不同 Graphics（一块 1×1 位图 vs 真实绘制面），极端字体下可能还残差几像素。
  // 说明行多截一个字完全不伤可读性，而骑到卡片边框上非常显眼 —— 代价不对称，所以留余量。
  constexpr float kNoteSlack = 6.0f;
  const float max_w = card.w - kPad * 2 - kNoteSlack;
  render::draw_text(*canvas, render::ellipsize(*canvas, text, 5, max_w), card.x + kPad, y, 5,
                    p.text_tertiary, true, kNoteH);
}

// 一个指标格：小标签 + 大数值。alert=true 时数值用警戒色（当前已越线）。
void draw_gauge(render::Canvas* canvas, const Palette& p, const RectF& cell, const std::string& label,
                const std::string& value, bool available, bool alert) {
  render::draw_text(*canvas, render::ellipsize(*canvas, label, 5, cell.w), cell.x, cell.y + 8, 5,
                    p.text_tertiary);
  const Color color = !available ? p.text_disabled : (alert ? p.danger : p.text_primary);
  // 数值用大一号字号，且**位置固定**（不做右对齐）：数值每拍都在变，
  // 右对齐会让整行数字左右跳动，读起来很累。
  render::draw_text(*canvas, render::ellipsize(*canvas, value, 2, cell.w), cell.x, cell.y + 28, 2,
                    color);
}

// 阈值 / 显示文案：不可用一律 "--"（与 metrics_math::format_temp 同一约定）。
std::string gauge_value(bool available, const std::string& text) {
  return available ? text : std::string("--");
}

std::string fan_value(const metrics_math::SensorSample& system) {
  if (system.fan_valid) return metrics_math::format_rpm(system.fan_rpm);
  // 老 NVIDIA 驱动只有百分比。这里显示百分比而不是 "--"：窗口转起来了就该看到，
  // 但单位必须一眼可辨 —— 把百分比当 RPM 会让人以为「转速 45 转」。
  if (system.fan_percent_valid) return metrics_math::format_percent(system.fan_percent);
  return "--";
}

metrics_math::Thresholds thresholds_of(const MetricsState& m) {
  metrics_math::Thresholds t;
  t.guard_enabled = m.guard_enabled;
  t.cpu_max_c = m.cpu_max_c;
  t.gpu_max_c = m.gpu_max_c;
  t.fan_max_rpm = m.fan_max_rpm;
  t.notify_sec = m.notify_sec;
  t.trust_acpi_cpu = m.trust_acpi_cpu;
  return t;
}

}  // namespace

float draw_page_metrics(FrameContext& fc, UiState& st, const Layout& page_layout) {
  const Palette& p = fc.palette();
  render::Canvas* canvas = fc.canvas();
  MetricsState& m = st.metrics;
  // 一次快照读全：本帧所有数值都来自同一拍，不会出现「CPU 是这拍、榜单是上拍」。
  const metrics_host::Snapshot snap = metrics_host::snapshot();
  // 「采集系统性能数据」总开关关掉时，页面必须当场按「没数据」画 —— 不能等采样线程
  // 下一拍停掉并清空快照，否则开关已经关了、页面还在显示停采前最后一拍/上一拍的读数。
  const bool collecting = m.metrics_enabled;

  const metrics_math::Thresholds thresholds = thresholds_of(m);
  // ACPI 温度是否参与判据：既要用户开了信任开关，也要这一拍的可信度校验通过
  // （恒定 5 分钟不变判为占位值，见 metrics_math::acpi_trustworthy）。
  const bool acpi_trusted = m.trust_acpi_cpu && snap.system.cpu_temp_trusted;
  int exceeded = 0;
  if (collecting && snap.valid) {
    exceeded = metrics_math::exceeded_metrics(snap.system, thresholds, acpi_trusted);
  }

  float y = page_layout.y + 24;

  // ───────────────────────── 卡片 1：实时读数条 ─────────────────────────
  {
    const RectF card = row_rect(page_layout, y, kGaugeH);
    render::draw_card(*canvas, card);

    const std::string cpu = collecting && snap.valid && snap.system.cpu_pct_valid
                                ? metrics_math::format_percent(snap.system.cpu_pct)
                                : "--";
    const std::string mem = collecting && snap.valid && snap.system.mem_pct_valid
                                ? metrics_math::format_percent(snap.system.mem_pct)
                                : "--";
    const std::string gpu = collecting && snap.valid && snap.system.gpu_pct_valid
                                ? metrics_math::format_percent(snap.system.gpu_pct)
                                : "--";
    const std::string cpu_temp = gauge_value(
        collecting && snap.system.cpu_temp_valid,
        metrics_math::format_temp(snap.system.cpu_temp_valid, snap.system.cpu_temp_c));
    const std::string gpu_temp = gauge_value(
        collecting && snap.system.gpu_temp_valid,
        metrics_math::format_temp(snap.system.gpu_temp_valid, snap.system.gpu_temp_c));

    struct Cell {
      const char* label;
      std::string value;
      bool available;
      bool alert;
    };
    const Cell cells[kGaugeCount] = {
        {"CPU 占用", cpu, collecting && snap.valid && snap.system.cpu_pct_valid, false},
        {"内存占用", mem, collecting && snap.valid && snap.system.mem_pct_valid, false},
        {"GPU 占用", gpu, collecting && snap.valid && snap.system.gpu_pct_valid, false},
        {"GPU 温度", gpu_temp, collecting && snap.system.gpu_temp_valid,
         (exceeded & metrics_math::kGuardGpuTemp) != 0},
        {"风扇转速", collecting ? fan_value(snap.system) : std::string("--"),
         collecting && (snap.system.fan_valid || snap.system.fan_percent_valid),
         (exceeded & metrics_math::kGuardFan) != 0},
        {"CPU 温度", cpu_temp, collecting && snap.system.cpu_temp_valid,
         (exceeded & metrics_math::kGuardCpuTemp) != 0},
    };

    const float inner = card.w - kPad * 2;
    const float cell_w = inner / static_cast<float>(kGaugeCount);
    for (int i = 0; i < kGaugeCount; ++i) {
      const RectF cell(card.x + kPad + static_cast<float>(i) * cell_w, card.y, cell_w,
                       card.h - kPad);
      draw_gauge(canvas, p, cell, cells[i].label, cells[i].value, cells[i].available,
                 cells[i].alert);
      // 格与格之间一条竖分隔线（数据密集但不堆装饰）：细到 1px 且上下留白，
      // 避免六格读数被看成一整行连续数字。
      if (i > 0) {
        render::fill_rect(*canvas, RectF(cell.x - 6.0f, card.y + 16.0f, 1.0f, card.h - 40.0f), p.stroke_card);
      }
    }
    // 采样进行中但还没出第一拍时给一句实话：CPU 占用需要两拍才有增量，
    // 因此刚打开页面那一下必然显示 "--"，不说清楚会被当成坏了。
    if (!collecting) {
      render::draw_text(*canvas, "已关闭「采集系统性能数据」，不再采样", card.x + kPad, card.y + card.h - 22,
                5, p.text_tertiary);
    } else if (!snap.valid) {
      render::draw_text(*canvas, "正在采集第一拍…", card.x + kPad, card.y + card.h - 22, 5, p.text_tertiary);
    }
    const std::string collect_label = collecting ? (snap.valid ? "采集中" : "等待首拍") : "已停用";
    const Tone collect_tone = !collecting ? Tone::Neutral : (snap.valid ? Tone::Success : Tone::Caution);
    const float chip_w = render::measure_text(*canvas, collect_label, 5) + 20.0f;
    render::draw_chip(*canvas, RectF(card.x + card.w - kPad - chip_w, card.y + card.h - 28,
                                    chip_w, 22.0f), Chip{collect_label, collect_tone});
  }
  y += kGaugeH + kCardGap;

  // ───────────────────────── 卡片 2：占用前三 ─────────────────────────
  {
    const float list_h = kPad * 2 + kRowH + kRowH * 3;
    const RectF card = row_rect(page_layout, y, list_h);
    render::draw_card(*canvas, card);
    draw_card_title(canvas, p, card, "占用前三的应用");

    // 榜单选择器：一格一个命令（命中表里没有分段控件的 BtnState，悬停下标由页面换算）。
    const float seg_w = 180.0f;
    const RectF seg_rect(card.x + card.w - kPad - seg_w, card.y + kPad - 2, seg_w, 28.0f);
    Segmented seg;
    seg.items = {"CPU", "内存", "显卡"};
    seg.selected = std::clamp(m.list_key, 0, 2);
    const int hover_id = static_cast<int>(fc.hover_id());
    seg.hover = -1;
    if (hover_id == static_cast<int>(CMD_METRICS_SELECT_CPU)) seg.hover = 0;
    if (hover_id == static_cast<int>(CMD_METRICS_SELECT_MEM)) seg.hover = 1;
    if (hover_id == static_cast<int>(CMD_METRICS_SELECT_GPU)) seg.hover = 2;
    seg.rect = seg_rect;
    if (row_visible(fc, seg_rect)) {
      const Cmd cmds[3] = {CMD_METRICS_SELECT_CPU, CMD_METRICS_SELECT_MEM, CMD_METRICS_SELECT_GPU};
      const float cell_w = seg_rect.w / 3.0f;
      for (int i = 0; i < 3; ++i) {
        fc.register_hit(RectF(seg_rect.x + static_cast<float>(i) * cell_w, seg_rect.y, cell_w,
                              seg_rect.h),
                        cmds[i]);
      }
      render::draw_segmented(*canvas, seg);
    }

    // 本帧画出来的行 → (pid, name)。命中表与它是同一帧产物，点击时按下标取回。
    const std::vector<metrics_host::Snapshot::Row>* list = &snap.top_cpu;
    if (m.list_key == 1) list = &snap.top_mem;
    if (m.list_key == 2) list = &snap.top_gpu;
    const std::vector<metrics_host::Snapshot::Row> no_rows;
    if (!collecting) list = &no_rows;

    m.rows.clear();
    for (size_t i = 0; i < list->size() && i < metrics_math::kTopCount; ++i) {
      const auto& row = (*list)[i];
      MetricsState::Row drawn;
      drawn.pid = row.pid;
      drawn.name = row.name;
      m.rows.push_back(drawn);
    }

    const float row_y0 = card.y + kPad + kRowH;
    for (size_t i = 0; i < m.rows.size(); ++i) {
      const auto& row = (*list)[i];
      const RectF row_rect_i(card.x + kPad, row_y0 + static_cast<float>(i) * kRowH,
                             card.w - kPad * 2, kRowH);
      if (row_visible(fc, row_rect_i)) {
        const bool allowed = row.kill_allowed;
        // 数值：按当前榜单给对应口径，整机百分比 / MB / GPU 百分比。
        std::string value;
        if (m.list_key == 0) {
          value = metrics_math::format_percent(row.cpu_pct);
        } else if (m.list_key == 1) {
          value = metrics_math::format_memory(row.mem_mb);
        } else {
          value = metrics_math::format_percent(row.gpu_pct);
        }
        // 数值列固定宽度右对齐到按钮左侧：数字宽度变化时不推动按钮。
        const float value_right = row_rect_i.x + row_rect_i.w - kBtnW - 16.0f;
        const float value_w = render::measure_text(*canvas, value, 0);
        render::draw_text(*canvas, value, value_right - value_w, row_rect_i.y, 0, p.text_secondary, true,
                  row_rect_i.h);

        // 名字：占满「左边到数值列」之间的空间，超长截断。
        const float name_max = std::max(80.0f, value_right - value_w - 16.0f - row_rect_i.x);
        if (allowed) {
          render::draw_text(*canvas, render::ellipsize(*canvas, row.name, 0, name_max), row_rect_i.x, row_rect_i.y, 0,
                    p.text_primary, true, row_rect_i.h);
        } else {
          // 不可结束：名字上移一行，原因写在**名字下面**，而不是横向挤在名字与数值之间
          // —— 横向排会与数值列重叠成一团（离屏截图实测过），两行排反而更好读。
          // 禁用按钮不注册命中（因此没有悬浮提示），所以原因必须写在行内。
          render::draw_text(*canvas, render::ellipsize(*canvas, row.name, 0, name_max), row_rect_i.x, row_rect_i.y + 1, 0,
                    p.text_primary, true, row_rect_i.h * 0.5f);
          const float reason_max = std::max(80.0f, value_right - row_rect_i.x - 8.0f);
          render::draw_text(*canvas, render::ellipsize(*canvas, row.kill_reason, 5, reason_max), row_rect_i.x,
                    row_rect_i.y + row_rect_i.h * 0.5f, 5, p.text_disabled, true,
                    row_rect_i.h * 0.5f);
        }

        Button kill;
        kill.text = "结束";
        kill.style = allowed ? BtnStyle::Danger : BtnStyle::Standard;
        kill.enabled = allowed;
        kill.rect = RectF(row_rect_i.x + row_rect_i.w - kBtnW,
                          row_rect_i.y + (row_rect_i.h - kBtnH) * 0.5f, kBtnW, kBtnH);
        draw_canvas_command_button(fc, kill, metrics_row_cmd(static_cast<int>(i)));
      }
    }

    if (m.rows.empty()) {
      const char* empty_text = "本机没有可用的 GPU 采集后端（见下方传感器状态）";
      if (!collecting) {
        empty_text = "已关闭「采集系统性能数据」，不再采样";
      } else if (m.list_key != 2) {
        empty_text = snap.valid ? "暂无进程占用数据" : "正在采集第一拍…";
      }
      render::draw_text(*canvas, empty_text, card.x + kPad, row_y0, 5, p.text_tertiary, true, kRowH);
    }
  }
  y += kPad * 2 + kRowH + kRowH * 3 + kCardGap;

  // ───────────────────────── 卡片 3：监控与预警 ─────────────────────────
  {
    // 高度 = 上下内边距 + 标题行 + 10 行控件 + 3 行说明（悬停提示开关各占一行）。
    // 行数写死在这里是刻意的：本卡不随数据条数变化，写死能保证「勾开关时卡片不跳版」。
    //
    // 标题行（kTitleH）必须和 ry 初值用同一个常量、且同样进 card_h：3.20.1 之前 card_h 里
    // 漏了它（只算 kPad * 2 + 行高总和），卡片比实际内容矮 8px，最后一条说明文字被卡片
    // 下边框横切过去、下半截落在卡片外，看起来像掉进了两张卡之间的缝里。
    const float card_h = kPad * 2 + kTitleH + kRowH * 10 + kNoteH * 3;
    const RectF card = row_rect(page_layout, y, card_h);
    render::draw_card(*canvas, card);
    draw_card_title(canvas, p, card, "监控与预警");

    float ry = card.y + kPad + kTitleH;

    // 高温守卫总开关（整行可点，与设置页的开关同一交互约定）。
    {
      const RectF row(card.x + kPad, ry, card.w - kPad * 2, kRowH);
      if (row_visible(fc, row)) {
        fc.register_hit(row, CMD_METRICS_TOGGLE_GUARD);
        render::draw_text(*canvas, "高温守卫", row.x, row.y, 0, p.text_primary, true, row.h);
        Switch sw;
        sw.on = m.guard_enabled;
        sw.rect = RectF(row.x + row.w - kSwitchTrackW, row.y + (row.h - kSwitchTrackH) * 0.5f,
                        kSwitchTrackW, kSwitchTrackH);
        const BtnState switch_state = fc.hover_id() == CMD_METRICS_TOGGLE_GUARD
                                          ? (fc.pressed_id() == CMD_METRICS_TOGGLE_GUARD
                                                 ? BtnState::Press
                                                 : BtnState::Hover)
                                          : BtnState::Normal;
        render::draw_switch(*canvas, sw, switch_state);
      }
    }
    ry += kRowH;

    // 守卫状态行：文案由纯逻辑层产出（thermal_guard_math::status_text），界面不自写措辞 ——
    // 它与「为什么现在不生效 / 还有几秒」是同一份真值，两处各写一遍必然漂。
    // 倒计时期间额外给一个「取消」按钮：需求要求 30 秒后才动作，用户必须能在机器前撤销。
    {
      thermal_guard_math::Inputs gi;
      gi.enabled = m.guard_enabled;
      gi.in_keep_awake_window = m.guard.window_active;
      gi.exceeded_mask = m.guard.exceeded_mask;
      gi.notify_sec = m.notify_sec;
      gi.now_ms = now_ms();
      const bool counting = thermal_guard_math::countdown_active(m.guard.state);
      const float cancel_w = counting ? (kBtnW + 12.0f) : 0.0f;
      const std::string status = thermal_guard_math::status_text(m.guard.state, gi);
      render::draw_text(*canvas, render::ellipsize(*canvas, status, 5, card.w - kPad * 2 - cancel_w),
                card.x + kPad, ry, 5, counting ? p.caution : p.text_tertiary, true, kNoteH);
      if (counting && row_visible(fc, RectF(card.x + kPad, ry, card.w - kPad * 2, kNoteH))) {
        Button cancel_btn;
        cancel_btn.text = "取消";
        cancel_btn.style = BtnStyle::Standard;
        cancel_btn.rect = RectF(card.x + card.w - kPad - kBtnW, ry - 4.0f, kBtnW, kBtnH);
        draw_canvas_command_button(fc, cancel_btn, CMD_METRICS_CANCEL_GUARD);
      }
    }
    ry += kNoteH;

    // 越线动作：休眠 / 睡眠。
    {
      const RectF row(card.x + kPad, ry, card.w - kPad * 2, kRowH);
      if (row_visible(fc, row)) {
        render::draw_text(*canvas, "越线后", row.x, row.y, 0, p.text_primary, true, row.h);
        const float seg_w = 160.0f;
        const RectF seg_rect(row.x + row.w - seg_w, row.y + 2, seg_w, 28.0f);
        Segmented seg;
        seg.items = {"休眠", "睡眠"};
        seg.selected = m.guard_action == metrics_math::GuardAction::Sleep ? 1 : 0;
        const int hv = static_cast<int>(fc.hover_id());
        seg.hover = hv == static_cast<int>(CMD_METRICS_ACTION_HIBERNATE)
                        ? 0
                        : (hv == static_cast<int>(CMD_METRICS_ACTION_SLEEP) ? 1 : -1);
        seg.rect = seg_rect;
        const Cmd cmds[2] = {CMD_METRICS_ACTION_HIBERNATE, CMD_METRICS_ACTION_SLEEP};
        const float cell_w = seg_rect.w / 2.0f;
        for (int i = 0; i < 2; ++i) {
          fc.register_hit(RectF(seg_rect.x + static_cast<float>(i) * cell_w, seg_rect.y, cell_w,
                                seg_rect.h),
                          cmds[i]);
        }
        render::draw_segmented(*canvas, seg);
      }
    }
    ry += kRowH;

    // 四条「标签 + 输入框 + 应用 + 当前生效值」。
    //
    // 输入框里是**草稿**（改了还没点「应用」时它与生效值不同），右侧那一格才是守卫真正
    // 在用的数 —— 两者同屏，用户一眼就能确认「我改的到底生效没有」。3.20.3 之前只有草稿，
    // 改完不点应用就直接关页面的话，看不出自己刚才那次编辑没落地。
    //
    // 0 = 该项关闭（与输入框提示语「0 = 关」同一口径），因此 0 显示「关」而不是让
    // format_temp 画出「0 °C」——「0 °C」看起来像真要去跟 0 度比。
    const auto applied_temp = [](int celsius) {
      // format_temp 的第一个参数是「读数是否可用」，这里给的是阈值不是读数，恒 true。
      return celsius > 0 ? metrics_math::format_temp(true, celsius) : std::string("关");
    };
    const auto applied_fan = [](int rpm) {
      return rpm > 0 ? metrics_math::format_rpm(rpm) : std::string("关");
    };
    struct FieldRow {
      const char* label;
      const char* field;
      Cmd cmd;
      bool available;
      std::string applied;  // 当前生效值（已格式化的文案）
    };
    const FieldRow fields[4] = {
        {"CPU 温度上限（℃）", "metrics_cpu_max", CMD_METRICS_APPLY_CPU_MAX,
         snap.system.cpu_temp_valid, applied_temp(m.cpu_max_c)},
        {"GPU 温度上限（℃）", "metrics_gpu_max", CMD_METRICS_APPLY_GPU_MAX,
         snap.system.gpu_temp_valid, applied_temp(m.gpu_max_c)},
        {"风扇上限（RPM）", "metrics_fan_max", CMD_METRICS_APPLY_FAN_MAX, snap.system.fan_valid,
         applied_fan(m.fan_max_rpm)},
        {"提醒倒计时（秒）", "metrics_notify_sec", CMD_METRICS_APPLY_NOTIFY_SEC, true,
         std::to_string(m.notify_sec) + " 秒"},
    };
    for (const auto& field : fields) {
      const RectF row(card.x + kPad, ry, card.w - kPad * 2, kRowH);
      if (row_visible(fc, row)) {
        // 传感器不可用的判据：标签用禁用色并加一个短后缀，输入框与「应用」仍然可用
        //（用户换机器后仍希望保留自己设过的阈值）。
        //
        // 标签必须**截断到固定列宽**：长标签（带后缀的那几条）不截断会压到输入框上，
        // 把框里的数字盖掉 —— 离屏截图实测过，看起来像「输入框里的值被吃了」。
        // 完整原因不在这里展开，统一由下方「传感器状态」卡片给出。
        const std::string label = std::string(field.label) + (field.available ? "" : "（不可用）");
        render::draw_text(*canvas, render::ellipsize(*canvas, label, 5, kThresholdLabelW - 8.0f), row.x, row.y, 5,
                  field.available ? p.text_secondary : p.text_disabled, true, row.h);
        const RectF input(row.x + kThresholdLabelW, row.y + 2.0f, kInputW, 28.0f);
        const RectF apply(input.x + kInputW + 8, row.y + 2.0f, kBtnW, kBtnH);
        edit_fields::draw_frame(fc, field.field, input);
        Button btn;
        btn.text = "应用";
        btn.rect = apply;
        draw_canvas_command_button(fc, btn, field.cmd);

        // 当前生效值：右对齐列不固定（窗口越窄越靠近按钮），因此按**剩余宽度**截断，
        // 与说明行同一约定（宁可少显示几个字，也不能压到卡片右边界外）。
        // 太窄时整格不画：挤在按钮边上的半截数字比不显示更容易被误读成别的值。
        const float applied_x = apply.x + apply.w + 16.0f;
        const float applied_w = card.x + card.w - kPad - applied_x;
        if (applied_w >= 56.0f) {
          render::draw_text(*canvas, render::ellipsize(*canvas, "当前 " + field.applied, 5, applied_w), applied_x, row.y, 5,
                    p.text_secondary, true, row.h);
        }
      }
      ry += kRowH;
    }

    // 信任 ACPI 热区温度（默认关，理由必须写在旁边）。
    {
      const RectF row(card.x + kPad, ry, card.w - kPad * 2, kRowH);
      if (row_visible(fc, row)) {
        fc.register_hit(row, CMD_METRICS_TOGGLE_TRUST_ACPI);
        render::draw_text(*canvas, "信任 ACPI 热区温度作为 CPU 判据", row.x, row.y, 0, p.text_primary, true,
                  row.h);
        Switch sw;
        sw.on = m.trust_acpi_cpu;
        sw.rect = RectF(row.x + row.w - kSwitchTrackW, row.y + (row.h - kSwitchTrackH) * 0.5f,
                        kSwitchTrackW, kSwitchTrackH);
        const BtnState switch_state = fc.hover_id() == CMD_METRICS_TOGGLE_TRUST_ACPI
                                          ? (fc.pressed_id() == CMD_METRICS_TOGGLE_TRUST_ACPI
                                                 ? BtnState::Press
                                                 : BtnState::Hover)
                                          : BtnState::Normal;
        render::draw_switch(*canvas, sw, switch_state);
      }
      ry += kRowH;
      // 说明行必须同时讲清两件事：① 热区不是封装温度（数值口径不同）；
      // ② 这条数据**需要管理员权限**才拿得到（实测：非提升时查不到实例）。
      // 只说 ① 会让用户以为自己机器不支持，而实际上提升一下就能用。
      draw_note(canvas, "ACPI 热区不等于 CPU 封装温度，且需以管理员身份启动才读得到；默认不参与触发",
                p, card, ry);
      ry += kNoteH;
    }

    // 悬停任务栏按钮时的占用提示（todo 第 8 条原话那个手势）。
    // 与下面的贴底悬浮条分开两个开关：前者是「悬停某个图标看它一个」，后者是「一眼看全部」，
    // 用户完全可能只要其中一个。
    {
      const RectF row(card.x + kPad, ry, card.w - kPad * 2, kRowH);
      if (row_visible(fc, row)) {
        fc.register_hit(row, CMD_METRICS_TOGGLE_TASKBAR_TIP);
        render::draw_text(*canvas, "悬停任务栏图标显示占用", row.x, row.y, 0, p.text_primary, true, row.h);
        Switch sw;
        sw.on = m.taskbar_tip_enabled;
        sw.rect = RectF(row.x + row.w - kSwitchTrackW, row.y + (row.h - kSwitchTrackH) * 0.5f,
                        kSwitchTrackW, kSwitchTrackH);
        const BtnState switch_state = fc.hover_id() == CMD_METRICS_TOGGLE_TASKBAR_TIP
                                          ? (fc.pressed_id() == CMD_METRICS_TOGGLE_TASKBAR_TIP
                                                 ? BtnState::Press
                                                 : BtnState::Hover)
                                          : BtnState::Normal;
        render::draw_switch(*canvas, sw, switch_state);
      }
      ry += kRowH;
    }

    // 通知区**第三方托盘图标**也弹占用（3.20.6）。单独一个开关，理由写在 settings_host 里：
    // 托盘图标本来就有系统自己的 tooltip，多一层提示挤在一起，要不要由用户自己定；
    // 系统图标（显示隐藏的图标 / 开始 / 网络 / 音量 / 时钟…）不受这一行影响，永远不弹。
    {
      const RectF row(card.x + kPad, ry, card.w - kPad * 2, kRowH);
      if (row_visible(fc, row)) {
        fc.register_hit(row, CMD_METRICS_TOGGLE_TRAY_TIP);
        render::draw_text(*canvas, "悬停托盘图标显示占用", row.x, row.y, 0, p.text_primary, true, row.h);
        Switch sw;
        sw.on = m.tray_tip_enabled;
        sw.rect = RectF(row.x + row.w - kSwitchTrackW, row.y + (row.h - kSwitchTrackH) * 0.5f,
                        kSwitchTrackW, kSwitchTrackH);
        const BtnState switch_state = fc.hover_id() == CMD_METRICS_TOGGLE_TRAY_TIP
                                          ? (fc.pressed_id() == CMD_METRICS_TOGGLE_TRAY_TIP
                                                 ? BtnState::Press
                                                 : BtnState::Hover)
                                          : BtnState::Normal;
        render::draw_switch(*canvas, sw, switch_state);
      }
      ry += kRowH;
    }

    // 悬浮条（todo 第 8 条）开关。
    {
      const RectF row(card.x + kPad, ry, card.w - kPad * 2, kRowH);
      if (row_visible(fc, row)) {
        fc.register_hit(row, CMD_METRICS_TOGGLE_OVERLAY);
        render::draw_text(*canvas, "贴底占用悬浮条", row.x, row.y, 0, p.text_primary, true, row.h);
        Switch sw;
        sw.on = m.overlay_enabled;
        sw.rect = RectF(row.x + row.w - kSwitchTrackW, row.y + (row.h - kSwitchTrackH) * 0.5f,
                        kSwitchTrackW, kSwitchTrackH);
        const BtnState switch_state = fc.hover_id() == CMD_METRICS_TOGGLE_OVERLAY
                                          ? (fc.pressed_id() == CMD_METRICS_TOGGLE_OVERLAY
                                                 ? BtnState::Press
                                                 : BtnState::Hover)
                                          : BtnState::Normal;
        render::draw_switch(*canvas, sw, switch_state);
      }
      ry += kRowH;
      draw_note(canvas, "鼠标移到屏幕底部的把手即可展开各应用的 CPU / 内存 / GPU 占用", p, card, ry);
      ry += kNoteH;
    }
    y += card_h + kCardGap;
  }

  // ───────────────────────── 卡片 4：传感器状态 ─────────────────────────
  {
    // 只把**真实存在的原因**写出来，逐行一条；全可用时这一行显示「全部指标可用」。
    std::vector<std::string> notes;
    if (!collecting) {
      notes.push_back("「采集系统性能数据」已关闭，未在采样");
    } else {
      if (!snap.system.unavailable_reason.empty()) {
        // 采集层用「；」分隔多条原因，这里拆开逐行显示（一行一条更好读）。
        std::string rest = snap.system.unavailable_reason;
        size_t pos = 0;
        while ((pos = rest.find("；")) != std::string::npos) {
          notes.push_back(rest.substr(0, pos));
          rest.erase(0, pos + 3);
        }
        if (!rest.empty()) notes.push_back(rest);
      }
      if (snap.unreadable_processes > 0) {
        notes.push_back("有 " + std::to_string(snap.unreadable_processes) +
                        " 个进程因权限不足未纳入统计（以管理员身份运行可读全）");
      }
      if (notes.empty()) notes.push_back("全部指标可用");
    }

    const float card_h = kPad * 2 + kNoteH * static_cast<float>(notes.size() + 1);
    const RectF card = row_rect(page_layout, y, card_h);
    render::draw_card(*canvas, card);
    draw_card_title(canvas, p, card, "传感器状态");
    float ny = card.y + kPad + kNoteH + 4;
    for (const auto& note : notes) {
      render::draw_text(*canvas, render::ellipsize(*canvas, note, 5, card.w - kPad * 2), card.x + kPad, ny, 5,
                p.text_secondary, true, kNoteH);
      ny += kNoteH;
    }
    y += card_h;
  }

  return y + 24;  // 内容底部（同一滚动坐标系），供 on_paint 计算滚动范围
}

}  // namespace gui
