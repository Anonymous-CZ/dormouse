// 计划中心页（3.14.0）：统一管理**两类**计划 —— 电源计划（休眠 / 睡眠 / 唤醒）与
// 软件计划（到点启动 / 停止某个已托管的软件）。
//
// 取代关系：原「计划」页（page_plans.cpp）与软件控制页的「关闭规则」区块都被本页吸收。
// 两条链路的存储与调度**一个字都没改**（plans.json + scheduler vs config.toml + program_host），
// 这里只做视图层聚合，聚合逻辑在 src/plan_center_math.h（纯逻辑，带单测）。
//
// 三处容易踩的坑（都在这里收口）：
//   1) 行内「取消」必须按**来源**分派：两类计划的 id 空间互不相干，只传 id 必然删错对象
//      （两个 id 恰好相同在真实数据里并不罕见 —— 都是自增/时间戳派生）；
//   2) 聚合结果按「电源修订号 + 软件计划修订号 + 当前筛选」缓存，不每帧重拼字符串
//      （3.12.3 那轮「打开界面就占 1% CPU」的教训）；倒计时不在缓存里，每帧现算；
//   3) 表单字段随计划类型切换，原生输入框的显隐由 edit_fields::update_visibility 负责，
//      页面只画当前生效的那一个（两边必须同时成立，否则会出现两个控件叠在一起）。
#include "gui/pages.h"

#include <algorithm>
#include <string>
#include <vector>

#include "gui/edit_fields.h"
#include "gui/program_host.h"
#include "plan_center_math.h"
#include "scheduler.h"

namespace gui {

namespace {

// 行内列宽（逻辑单位）。右侧固定块 = 操作列 + 到期列 +（可选）创建列。
constexpr float kActionsColW = 94.0f;
constexpr float kDueColW = 160.0f;
constexpr float kCreatedColW = 150.0f;
constexpr float kColGap = 12.0f;

// 表单里的类型 / 触发 / 重复分段按钮宽度与间距。
constexpr float kKindW = 104.0f;
constexpr float kKindGap = 6.0f;
constexpr float kChipH = 30.0f;
constexpr float kFormRowStep = 40.0f;

// 计划类型（下标与 ui_ids.h 的 kPlanKindCount 一致）。
constexpr const char* kKinds[] = {"休眠（S4）", "睡眠（S3）", "唤醒（RTC）", "启动软件",
                                  "停止软件"};
constexpr const char* kTriggers[] = {"倒计时（分钟）", "定点时刻（HH:MM）"};
// 顺序与 wake_repeat::Repeat 的枚举序一致（0=一次性 1=每天 2=工作日 3=每周）。
constexpr const char* kRepeats[] = {"一次性", "每天", "工作日", "每周"};

bool is_program_kind(int kind) { return kind >= 3; }

struct PlanColumns {
  bool created = false;
  bool countdown = false;
  float due_x = 0;
  float created_x = 0;
  float label_w = 0;
};

PlanColumns plan_columns(const Layout& l) {
  PlanColumns c;
  c.created = l.w >= kActionsColW + kDueColW + kCreatedColW + 200.0f;
  c.countdown = l.w >= kActionsColW + kDueColW + 240.0f;
  c.created_x = l.x + l.w - kActionsColW - kCreatedColW;
  c.due_x = l.x + l.w - kActionsColW - (c.created ? kCreatedColW : 0.0f) - kDueColW;
  c.label_w = std::max(0.0f, c.due_x - (l.x + 48.0f) - kColGap);
  return c;
}

// 表单卡片高度：随「是否定点 / 是否每周 / 是否软件类」变化。抽成一份纯计算，
// 避免「先画卡片再逐行排版」时高度与内容对不上（卡片底边压住按钮或空出一大块）。
float form_height(const PlanCenterState& form) {
  const bool fixed_time = form.trigger == 1;
  const bool repeating = fixed_time && form.repeat != 0;
  float h = 16.0f;                        // 顶部内边距
  h += kFormRowStep;                      // 计划类型
  h += kFormRowStep;                      // 触发方式
  h += 38.0f;                             // 数值 / 时刻（+「选择」按钮）
  // 重复方式（3.15.0 起独占一行）：原先挤在时刻行右侧，chips 一直排到 l.x+544，
  // 而最小窗口（kMinW 760 → 内容区 472）下最后一格会伸出卡片、被窗口裁掉。
  if (fixed_time) h += 38.0f;
  if (is_program_kind(form.kind)) h += kFormRowStep;      // 目标软件
  if (form.repeat == 3 && fixed_time) h += 34.0f;         // 每周的周几勾选
  if (repeating) h += 38.0f;                              // 重复次数
  h += 38.0f;                             // 备注
  h += 52.0f;                             // 按钮行
  return h;
}

// 分段选项格：整块可点 + 未选中时补 hover 底色（原先除选中态外毫无反馈，
// 鼠标划过去看不出它可点）。
void option_cell(FrameContext& fc, const RectF& r, Cmd cmd, const char* text, bool selected) {
  const Palette& p = fc.palette();
  render::Canvas* canvas = fc.canvas();
  fc.register_hit(r, cmd);
  if (selected) {
    render::draw_chip(*canvas, r, Chip{text, Tone::Accent});
    return;
  }
  const bool hovered = (fc.hover_id() == cmd);
  if (hovered) render::fill_rounded_safe(*canvas, r, p.control_hover, 4);
  render::draw_rounded_stroke(*canvas, r, hovered ? p.stroke_strong : p.stroke_control, 4);
  render::draw_text(*canvas, text, r.x + 10, r.y, 0, p.text_secondary, true, r.h);
}

// 软件计划行的图标：启动用盾牌 + 成功色、停止用盾牌 + 危险色（电源行仍用动作身份色）。
const char* row_icon(const plan_center::Row& row) {
  if (row.source == plan_center::Source::Program) return icons::SHIELD;
  return action_icon(row.action);
}

Color row_color(const plan_center::Row& row) {
  if (row.source == plan_center::Source::Power) return action_color(action_index(row.action));
  return row.action == "stop" ? current_palette().danger : current_palette().success;
}

const char* source_label(plan_center::Source source) {
  return source == plan_center::Source::Program ? "软件" : "电源";
}

}  // namespace

float draw_page_plan_center(FrameContext& fc, UiState& st, const Layout& page_layout) {
  const Palette& p = fc.palette();
  const Layout& l = page_layout;
  render::Canvas* canvas = fc.canvas();
  PlanCenterState& form = st.plan_center;
  float y = l.y;

  render::draw_text(*canvas, "计划中心", l.x, y, 3, p.text_primary);
  render::draw_text(*canvas, "统一管理电源计划与软件计划（定时启动 / 停止软件）", l.x, y + 30, 1,
            p.text_tertiary);
  y += 52;

  // 命令栏：新建 + 筛选
  Button new_btn;
  new_btn.text = "新建计划";
  new_btn.icon = icons::PLUS;
  new_btn.style = BtnStyle::Accent;
  new_btn.rect = RectF(l.x, y, 120, 32);
  draw_canvas_command_button(fc, new_btn, CMD_PLANS_NEW);

  Segmented filter;
  filter.items = {"全部", "待执行", "已结束"};
  filter.selected = st.plans_filter;
  const float fw = 260;
  const Cmd filter_hover = fc.hover_id();
  filter.hover = filter_hover == CMD_PLANS_FILTER_ALL      ? 0
                 : filter_hover == CMD_PLANS_FILTER_ACTIVE ? 1
                 : filter_hover == CMD_PLANS_FILTER_DONE   ? 2
                                                           : -1;
  filter.rect = RectF(l.x + l.w - fw, y, fw, 32);
  fc.register_hit(RectF(filter.rect.x, filter.rect.y, fw / 3, 32), CMD_PLANS_FILTER_ALL);
  fc.register_hit(RectF(filter.rect.x + fw / 3, filter.rect.y, fw / 3, 32),
                  CMD_PLANS_FILTER_ACTIVE);
  fc.register_hit(RectF(filter.rect.x + 2 * fw / 3, filter.rect.y, fw / 3, 32),
                  CMD_PLANS_FILTER_DONE);
  render::draw_segmented(*canvas, filter);
  y += 44;

  // ── 新建表单 ──
  if (form.open) {
    const bool program_kind = is_program_kind(form.kind);
    const bool fixed_time = form.trigger == 1;
    const bool repeating = fixed_time && form.repeat != 0;
    const float card_h = form_height(form);
    render::draw_card(*canvas, RectF(l.x, y, l.w, card_h));

    float fy = y + 16;
    // 计划类型：电源三种 + 软件两种。软件类必须先选一个已托管的软件（否则到点无事可做）。
    render::draw_text(*canvas, "类型", l.x + 20, fy, 1, p.text_secondary);
    for (int i = 0; i < kPlanKindCount; ++i) {
      option_cell(fc, RectF(l.x + 80 + i * (kKindW + kKindGap), fy - 4, kKindW, kChipH),
                  plan_kind_cmd(i), kKinds[i], i == form.kind);
    }
    fy += kFormRowStep;

    // 触发方式
    render::draw_text(*canvas, "触发", l.x + 20, fy, 1, p.text_secondary);
    for (int i = 0; i < kPlanTriggerCount; ++i) {
      option_cell(fc, RectF(l.x + 80 + i * 160, fy - 4, 154, kChipH), plan_trigger_cmd(i),
                  kTriggers[i], i == form.trigger);
    }
    fy += kFormRowStep;

    // 数值 / 时刻：同位置的两个原生控件按触发方式二选一（见 edit_fields::update_visibility）。
    render::draw_text(*canvas, fixed_time ? "时刻" : "数值", l.x + 20, fy, 1, p.text_secondary);
    const RectF input(l.x + 80, fy - 6, 140, 30);
    edit_fields::draw_frame(fc, fixed_time ? "plan_time" : "plan_countdown", input);
    if (fixed_time) {
      // 「选择」按钮（3.15.0）：打开自绘的时/分面板。原先这里就是原生 DTP —— 它在深色主题下
      // 永远是一块白底输入框（不吃 WM_CTLCOLOREDIT），且内边距/字体/边框都没法和自绘界面统一。
      Button pick_time;
      pick_time.text = "选择";
      pick_time.icon = icons::CLOCK;
      pick_time.style = BtnStyle::Standard;
      pick_time.rect = RectF(input.x + input.w + 8, fy - 6, 88, 30);
      pick_time.tooltip = "打开时刻面板，按时 / 分方格选择（也可直接在输入框里敲 HH:MM）";
      draw_canvas_command_button(fc, pick_time, CMD_PLANS_PICK_TIME);
    }
    fy += 38;

    // 重复方式：只对「定点时刻」有意义（倒计时只有一次），3.15.0 起独占一行（理由见 form_height）。
    if (fixed_time) {
      render::draw_text(*canvas, "重复", l.x + 20, fy, 1, p.text_secondary);
      for (int i = 0; i < kPlanRepeatCount; ++i) {
        option_cell(fc, RectF(l.x + 80 + i * 62, fy - 4, 58, kChipH), plan_repeat_cmd(i),
                    kRepeats[i], i == form.repeat);
      }
      fy += 38;
    }

    // 目标软件（仅软件类）：按钮上直接显示已选软件名，点开模态弹层选择。
    if (program_kind) {
      render::draw_text(*canvas, "目标软件", l.x + 20, fy, 1, p.text_secondary);
      const std::string name = fc.program_display_name(form.program_id);
      const std::string text = form.program_id.empty()
                                   ? "选择软件…"
                                   : (name.empty() ? "已删除的软件" : name);
      Button pick;
      pick.text = text;
      pick.style = BtnStyle::Standard;
      pick.rect = RectF(l.x + 80, fy - 5, 220, 30);
      pick.tooltip = "从已托管的软件里选一个（在「软件控制」页新增）";
      draw_canvas_command_button(fc, pick, CMD_PLANS_PICK_PROGRAM);
      fy += kFormRowStep;
    }

    // 每周指定星期（仅「每周」+ 定点）：7 个小方框，可多选，选中至少一个才能创建。
    // 与唤醒页同一套网格小格视觉（draw_toggle_cell）：等宽小格 + 文字居中 + 方角。
    // 这里不要改用 option_cell —— 那是「标签 chip」（左对齐 + 胶囊选中态），
    // 套在等宽小格上会出现文字偏右（3.15.1 用户报告的偏移就是这么来的）。
    if (form.repeat == 3 && fixed_time) {
      render::draw_text(*canvas, "星期", l.x + 20, fy, 1, p.text_secondary);
      for (int i = 0; i < kPlanWeekdayCount; ++i) {
        const bool on = (form.weekdays & (1u << i)) != 0;
        const std::string label = wake_repeat::weekday_label(i);
        draw_canvas_toggle_cell(fc, RectF(l.x + 80 + i * 40, fy - 4, 36, kChipH), plan_weekday_cmd(i),
                         label, on, std::string("周") + label, 0);
      }
      fy += 34;
    }

    // 重复次数（仅重复形态）：留空 / 0 = 不限。
    if (repeating) {
      render::draw_text(*canvas, "次数", l.x + 20, fy, 1, p.text_secondary);
      edit_fields::draw_frame(fc, "plan_repeat_count", RectF(l.x + 80, fy - 6, 96, 30));
      render::draw_text(*canvas, "留空或 0 = 不限次数；填 N 则触发 N 次后自动结束", l.x + 188, fy, 5,
                p.text_tertiary);
      fy += 38;
    }

    render::draw_text(*canvas, "备注", l.x + 20, fy, 1, p.text_secondary);
    edit_fields::draw_frame(fc, "plan_label", RectF(l.x + 80, fy - 6, 220, 30));

    Button create_btn;
    create_btn.text = "创建计划";
    create_btn.style = BtnStyle::Accent;
    create_btn.rect = RectF(l.x + l.w - 220, y + card_h - 46, 100, 30);
    draw_canvas_command_button(fc, create_btn, CMD_PLANS_CREATE);
    Button cancel_btn;
    cancel_btn.text = "取消";
    cancel_btn.style = BtnStyle::Subtle;
    cancel_btn.rect = RectF(l.x + l.w - 110, y + card_h - 46, 90, 30);
    draw_canvas_command_button(fc, cancel_btn, CMD_PLANS_CANCEL_FORM);

    if (!form.error.empty()) {
      render::draw_text(*canvas, render::ellipsize(*canvas, form.error, 0, l.w - 260), l.x + 20, y + card_h - 42, 0, p.danger);
    }
    y += card_h + 8;
  }

  // ── 聚合列表 ──
  // 缓存判据：两类来源的修订号 + 当前筛选。都不变时直接画缓存（不重拼任何字符串）；
  // 倒计时用 due_at_ms 现算，因此缓存不会让倒计时冻结。
  const uint64_t power_rev = fc.power_revision();
  const uint64_t program_rev = program_host::schedule_revision(st);
  if (form.cached_power_revision != power_rev || form.cached_program_revision != program_rev ||
      form.cached_filter != st.plans_filter) {
    auto rows = plan_center::build(fc.schedules(), fc.program_schedules(),
                                   [&fc](const std::string& id) {
                                     return fc.program_display_name(id);
                                   },
                                   now_ms(), power::local_offset_ms());
    form.cached_rows = plan_center::apply_filter_and_sort(std::move(rows), st.plans_filter);
    form.cached_power_revision = power_rev;
    form.cached_program_revision = program_rev;
    form.cached_filter = st.plans_filter;
  }
  const std::vector<plan_center::Row>& rows = form.cached_rows;
  form.visible_rows.clear();

  const PlanColumns col = plan_columns(l);
  const int64_t now = now_ms();

  if (!rows.empty()) {
    render::draw_hline(*canvas, l.x, l.x + l.w, y + 1, p.stroke_control);
    render::draw_text(*canvas, "计划", l.x + 48, y + 8, 5, p.text_tertiary);
    render::draw_text(*canvas, "到期时间", col.due_x, y + 8, 5, p.text_tertiary);
    if (col.created) render::draw_text(*canvas, "创建时间", col.created_x, y + 8, 5, p.text_tertiary);
    render::draw_text(*canvas, "操作", l.x + l.w - kActionsColW, y + 8, 5, p.text_tertiary);
    y += 26;
  }

  for (const auto& row : rows) {
    // 行内命令按「本帧渲染下标」编码，点击时经 visible_rows 还原（来源 + id）。
    const int row_index = static_cast<int>(form.visible_rows.size());
    form.visible_rows.push_back(PlanRowRef{row.source, row.id});

    const Cmd cancel_cmd = row_cmd(row_index, kRowSlotCancel);
    const bool row_hovered = row.active && fc.hover_id() == cancel_cmd;
    render::draw_card(*canvas, RectF(l.x, y, l.w, 52), 6.0f, row_hovered);
    canvas->draw_icon( row_icon(row), l.x + 26, y + 26, 20, row_color(row));

    // 标题行把「重复描述」一并写进去：否则「每天 07:30」与「一次性」在列表里长得一模一样，
    // 用户会以为删掉就没事了（实际它每天都会自己排下一次）。
    std::string label = row.title;
    if (!row.detail.empty()) label += " · " + row.detail;
    if (col.label_w > 20) {
      render::draw_text(*canvas, render::ellipsize(*canvas, label, 0, col.label_w), l.x + 48, y + 8, 0, p.text_primary);
    }

    // 状态徽章 + 来源徽章（电源 / 软件：两类计划混在一条列表里，必须能一眼区分）
    const StatusChip sc = status_chip(row.status);
    const float sw = render::measure_text(*canvas, sc.text, 5) + 20;
    render::draw_chip(*canvas, RectF(l.x + 48, y + 28, sw, 18), Chip{sc.text, sc.tone});
    render::draw_chip(*canvas, RectF(l.x + 48 + sw + 6, y + 28, 46, 18),
              Chip{source_label(row.source), Tone::Neutral});

    // 到期时间 + 倒计时（倒计时现算，不走缓存）
    render::draw_text(*canvas, render::ellipsize(*canvas, row.due_local, 1, kDueColW), col.due_x, y + 8, 1, p.text_secondary);
    if (col.countdown && row.active && row.due_at_ms > now) {
      render::draw_text(*canvas, fmt_countdown((row.due_at_ms - now) / 1000), col.due_x, y + 28, 6,
                p.text_primary);
    }
    if (col.created) {
      render::draw_text(*canvas, render::ellipsize(*canvas, row.created_at_local, 5, kCreatedColW), col.created_x, y + 18, 5,
                p.text_tertiary);
    }

    // 行内操作：取消 / 删除（按来源分派，见 commands.cpp 的 on_plan_center_command）。
    if (row.active) {
      const RectF cancel(l.x + l.w - 82, y + 11, 62, 26);
      if (row_index < kMaxVisibleRows) {
        fc.register_hit(cancel, cancel_cmd, "取消这条计划");
      }
      const bool hovered = fc.hover_id() == cancel_cmd;
      if (hovered) render::fill_rounded_safe(*canvas, cancel, p.danger_soft, 4);
      canvas->draw_icon(icons::TRASH, cancel.x + 14, cancel.y + 13, 14,
                        hovered ? p.danger : p.text_tertiary);
      canvas->draw_text("取消", cancel.x + 26, cancel.y, render::FontRole::Small,
                       hovered ? p.danger : p.text_secondary, true, cancel.h);
    }
    y += 60;
  }
  if (rows.empty()) {
    const bool filtered = st.plans_filter != 0;
    const RectF empty_card(l.x, y + 8, l.w, 86);
    render::draw_card(*canvas, empty_card);
    canvas->draw_icon(filtered ? icons::MENU : icons::PLANS, l.x + 30, y + 51, 22,
                      p.text_tertiary);
    render::draw_text(*canvas, filtered ? "没有符合条件的计划" : "这里还没有计划", l.x + 52, y + 28,
                      1, p.text_primary);
    render::draw_text(*canvas, filtered ? "切换筛选条件，或新建一条计划" : "点击上方“新建计划”开始安排动作",
                      l.x + 52, y + 52, 5, p.text_secondary);
    y += 102;
  }
  // 内容底部（含一点下内边距）：on_paint 用它与可视区底部算出滚动范围。
  return y + 8;
}

}  // namespace gui
