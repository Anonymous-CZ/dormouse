// 唤醒页：布防状态条 → 自定义布防（倒计时 / 定点两张独立卡片）→ 唤醒后保持清醒 → 能力边界。
//
// 3.9.6 起的布局调整（原来：120 高的大状态卡 + 一张塞了两个输入的窄「自定义」卡）：
//   · 布防状态压成 56 高单行条：左「已布防 + 剩余 HH:MM:SS（等宽小号）」+ 重复日程徽章，
//     右「8 小时后布防 / 撤销[全部]」；未布防态同高，右侧是「明早 08:00 / 8 小时后」。
//   · 「自定义」拆成倒计时唤醒、定点唤醒两张卡片，各自有独立确认按钮与独立校验 ——
//     原先两个输入挤在一行共用一句说明，用户很难看清自己点的按钮对应哪个输入框。
//   · 定点卡多一行「重复」分段选择（一次性 / 每天 / 工作日）：带钟点的唤醒才谈得上重复，
//     所以倒计时卡不涉及；每天 / 工作日由客户端在到点后自动布防下一次（见 wake_repeat.h）。
//   · 3.10.0：唤醒定时器多条并存，状态条显示**最近一条** + 「共 N 条」，右侧按钮是
//     「8 小时后布防（新增一条）」与「撤销全部」。逐条撤销在计划中心页。
//   · 3.14.0：定点卡的重复选择补齐「每周指定星期」与「重复次数」（与计划中心同一套
//     wake_repeat::Spec）；第三行放周几勾选 + 次数输入，卡片由 108 加高到 122。
//
// 本页是**固定布局、不参与滚动**的页面：任何加高都要同步抬高 ui_ids.h 的 kMinH，
// 否则最小窗口下底部的电源策略 InfoBar 与复制按钮会被推到可视区外且无法滚动看到。
// 3.14.0 用掉了约 14 单位余量（内容底部 ≈668，kMinH 700 仍容得下）。
#include "gui/pages.h"

#include <string>

#include "gui/edit_fields.h"
#include "wake_policy.h"
#include "wake_repeat.h"

namespace gui {

namespace {

// 策略结论 → InfoBar 语义色。Unknown（没读到/读不懂）刻意用中性色：那不是「正常」，
// 但也不该用红/橙去制造一个读不到就报警的假故障。
Tone wake_policy_tone(wake_policy::Level level) {
  switch (level) {
    case wake_policy::Level::Ok: return Tone::Success;
    case wake_policy::Level::WarnImportantOnly: return Tone::Caution;
    case wake_policy::Level::DangerDisabled: return Tone::Danger;
    default: return Tone::Neutral;
  }
}

// 重复日程的徽章文案（"每天 07:30" / "每周 一三五 09:00 · 剩余 3 次"）。状态条的
// 「已布防」与「未布防」两种形态共用一份，文案本身来自 wake_repeat::describe —— 与计划中心
// 的列表描述同源，两处不可能漂移（自己拼一次就会漏掉周几与剩余次数）。
std::string repeat_chip_text(const wake_repeat::Spec& spec) {
  return wake_repeat::describe(spec);
}

// 状态条左侧的行内标识（重复日程 / 共 N 条）：优先画成徽章（与页面其它徽章同一套视觉），
// 窄窗口放不下时退化成同色小字（按剩余宽度截断），再放不下就不画 —— 绝不能让它压到右端的
// 按钮上（最小窗口宽度下内容是贴着的，右边那两个按钮是这一行唯一可点的东西）。
// 返回本标识占用的宽度（0 = 没画），调用方据此把下一个标识往后排。
float draw_row_badge(render::Canvas* canvas, float x, float right_limit, float row_y, float row_h,
                     const std::string& text, Tone tone, bool dot) {
  const float room = right_limit - x;
  if (room <= 24) return 0;
  const float chip_w = render::measure_text(*canvas, text, 5) + 20;  // 与 draw_chip 的左右内边距一致
  if (chip_w <= room) {
    render::draw_chip(*canvas, RectF(x, row_y + (row_h - 22) / 2, chip_w, 22),
                      Chip{text, tone, dot});
    return chip_w;
  }
  const std::string clipped = render::ellipsize(*canvas, text, 5, room);
  render::draw_text(*canvas, clipped, x, row_y, 5, current_palette().caution, true, row_h);
  return render::measure_text(*canvas, clipped, 5);
}

// 「重复日程还在、但当前没有布防」的那一条：多定时器并存后没有全局生效态可查，只能从计划
// 快照里找（状态为待执行 + 带重复方式的唤醒计划 = 布防失败 / 刚恢复还没补位）。
// 找不到返回空串。
std::string pending_repeat_text(const std::vector<scheduler::ScheduleOut>& snap) {
  for (const auto& s : snap) {
    if (s.action != "wake" || s.status != "scheduled") continue;
    if (s.repeat == "once" || s.repeat.empty()) continue;
    return repeat_chip_text(s.repeat_spec());
  }
  return std::string();
}

}  // namespace

void draw_page_wake(FrameContext& fc) {
  const Palette& p = fc.palette();
  const Layout& l = fc.layout();
  render::Canvas* canvas = fc.canvas();
  float y = l.y;

  render::draw_text(*canvas, "唤醒定时器", l.x, y, 3, p.text_primary);
  render::draw_text(*canvas, "固件级 RTC 闹钟，进程休眠期间依然有效", l.x, y + 30, 1, p.text_tertiary);
  y += 56;

  // ── 布防状态条（3.9.6：120 高的大卡压成 56 高单行；3.10.0 起多条唤醒并存）──
  // 剩余时间用等宽小号（font 6 = Consolas 14）：单行里比大号字体更好扫读，也不会因为
  // 小时数位数变化（9:59:59 → 10:00:00）把后面的徽章推来推去。
  // 多条并存后这里显示**最近一条**，并用「共 N 条」徽章标明还有别的 —— 逐条撤销在计划页。
  const auto& wake = fc.wake_status();
  const int armed = fc.armed_wake_count();
  const float row_h = 56.0f;
  // 右侧两个按钮的位置：徽章可用的右边界取它们左侧再留一点空。
  const float buttons_x = l.x + l.w - 250;
  const float badges_limit = buttons_x - 12;
  render::draw_card(*canvas, RectF(l.x, y, l.w, row_h));
  if (wake.has_value()) {
    int64_t remain = wake->due_at_ms - now_ms();
    if (remain < 0) remain = 0;
    float bx = l.x + 20;
    const float armed_badge_w = draw_row_badge(canvas, bx, badges_limit, y, row_h, "已布防",
                                                Tone::Success, true);
    if (armed_badge_w > 0) bx += armed_badge_w + 8;
    const std::string remain_text = "剩余 " + fmt_countdown(remain / 1000);
    render::draw_text(*canvas, remain_text, bx, y, 6, p.text_primary, true, row_h);
    bx += render::measure_text(*canvas, remain_text, 6) + 12;
    // 重复日程徽章：这是「这一条会不会自己接着排下一次」的唯一标识，必须一眼可见。
    if (wake->repeat != wake_repeat::Repeat::Once) {
      const float used =
          draw_row_badge(canvas, bx, badges_limit, y, row_h, repeat_chip_text(wake->spec()),
                         Tone::Caution, true);
      if (used > 0) bx += used + 8;
    }
    // 总条数：多条并存时用户必须知道还有别的定时器在排（否则会以为「撤销」只撤这一条）。
    if (armed > 1) {
      draw_row_badge(canvas, bx, badges_limit, y, row_h,
                     "共 " + std::to_string(armed) + " 条", Tone::Neutral, false);
    }
    Button b1;
    b1.text = "8 小时后布防";
    b1.style = BtnStyle::Standard;
    b1.rect = RectF(buttons_x, y + 12, 120, 32);
    draw_canvas_command_button(fc, b1, CMD_WAKE_8H);
    Button b2;
    b2.text = armed > 1 ? "撤销全部" : "撤销唤醒";
    b2.style = BtnStyle::Danger;
    b2.rect = RectF(l.x + l.w - 120, y + 12, 100, 32);
    draw_canvas_command_button(fc, b2, CMD_WAKE_DISARM);
  } else {
    float bx = l.x + 20;
    const float unarmed_badge_w = draw_row_badge(canvas, bx, badges_limit, y, row_h, "未布防",
                                                  Tone::Neutral, true);
    if (unarmed_badge_w > 0) bx += unarmed_badge_w + 8;
    const std::string pending = pending_repeat_text(fc.schedules());
    if (!pending.empty()) {
      // 「重复日程还在、但当前没有布防」= 上一次布防失败（无唤醒权限等）。这不是正常
      // 状态，也不可能靠页面自愈，必须显式说出来，否则用户只会看到一条不会醒的日程。
      draw_row_badge(canvas, bx, badges_limit, y, row_h, pending + " · 尚未布防", Tone::Caution,
                     true);
    } else {
      const std::string hint = "到点由固件自动开机，无需程序驻留";
      const float avail = badges_limit - bx;
      if (avail > 0) {
        render::draw_text(*canvas, render::ellipsize(*canvas, hint, 5, avail), bx, y, 5, p.text_tertiary, true, row_h);
      }
    }
    Button b1;
    b1.text = "明早 08:00 唤醒";
    b1.style = BtnStyle::Accent;
    b1.rect = RectF(l.x + l.w - 280, y + 12, 140, 32);
    draw_canvas_command_button(fc, b1, CMD_WAKE_TMR8);
    Button b2;
    b2.text = "8 小时后";
    b2.style = BtnStyle::Standard;
    b2.rect = RectF(l.x + l.w - 130, y + 12, 110, 32);
    draw_canvas_command_button(fc, b2, CMD_WAKE_8H);
  }
  y += 64;

  // ── 自定义区说明（区域级，不再挂在某一张卡上）──
  render::draw_text(*canvas, "自定义（每条新计划各自布防，互不替换）", l.x, y + 4, 1, p.text_secondary);
  y += 24;

  // ── 倒计时唤醒（独立卡片 + 独立确认按钮）──
  render::draw_card(*canvas, RectF(l.x, y, l.w, 72));
  render::draw_text(*canvas, "倒计时唤醒", l.x + 20, y + 10, 2, p.text_primary);
  render::draw_text(*canvas, "以当前时刻起算，N 小时后由固件开机；只唤醒一次", l.x + 20, y + 36, 5,
            p.text_tertiary);
  {
    const float btn_w = 110;
    const float btn_x = l.x + l.w - 20 - btn_w;
    RectF hinput(btn_x - 12 - 60 - 28, y + 22, 60, 28);
    render::draw_text(*canvas, "小时", hinput.x - 28, y, 5, p.text_secondary, true, 72);
    edit_fields::draw_frame(fc, "wake_hours", hinput);
    Button set_hours;
    set_hours.text = "小时后布防";
    set_hours.style = BtnStyle::Standard;
    set_hours.rect = RectF(btn_x, y + 22, btn_w, 28);
    draw_canvas_command_button(fc, set_hours, CMD_WAKE_SET_HOURS);
  }
  y += 80;

  // ── 定点唤醒（独立卡片 + 独立确认按钮 + 重复日程）──
  // 3.14.0 卡片由 108 加高到 122：第三行现在要同时放「每周」的周几勾选与「重复次数」。
  // 本页固定布局，加高 14 后内容底部约 668，仍在 kMinH=700 的余量内（见 ui_ids.h 的说明）。
  render::draw_card(*canvas, RectF(l.x, y, l.w, 122));
  render::draw_text(*canvas, "定点唤醒", l.x + 20, y + 10, 2, p.text_primary);
  {
    // 定点时刻（3.15.0 起是普通 EDIT + 右侧「选择」按钮）：原生 DTP 已退役 —— 它在深色主题下
    // 永远是一块白底输入框，且内边距 / 字体 / 边框都无法与自绘界面统一（见 version.h 3.15.0）。
    // 布局：… [时刻输入框 104] [选择 30] [定点布防 88]，按钮统一 30 高，与输入框同一条中线。
    const float btn_w = 88;
    const float pick_w = 30;
    const float gap = 8;
    const float btn_x = l.x + l.w - 20 - btn_w;
    RectF ainput(btn_x - 12 - pick_w - gap - 104, y + 8, 104, 30);
    edit_fields::draw_frame(fc, "wake_at", ainput);
    Button pick_time;
    pick_time.text = "";
    pick_time.icon = icons::CLOCK;
    pick_time.style = BtnStyle::Standard;
    pick_time.rect = RectF(ainput.x + ainput.w + gap, y + 8, pick_w, 30);
    pick_time.tooltip = "打开时刻面板，按时 / 分方格选择（也可直接在输入框里敲 HH:MM）";
    draw_canvas_command_button(fc, pick_time, CMD_WAKE_PICK_TIME);
    Button set_at;
    set_at.text = "定点布防";
    set_at.style = BtnStyle::Accent;
    set_at.rect = RectF(btn_x, y + 8, btn_w, 30);
    draw_canvas_command_button(fc, set_at, CMD_WAKE_SET_AT);
  }
  {
    // 重复方式分段选择。命中区必须与 draw_segmented 的等分逻辑同源（rect.w / 项数），
    // 四格各 62：一次性 / 每天 / 工作日 / 每周（3.14.0 补齐「每周指定星期」，与计划中心
    // 共用同一套 wake_repeat::Spec 语义）。
    const float seg_w = 62;
    render::draw_text(*canvas, "重复", l.x + 20, y, 1, p.text_secondary, true, 108);
    Segmented repeat;
    repeat.items = {wake_repeat::display_name(wake_repeat::Repeat::Once),
                    wake_repeat::display_name(wake_repeat::Repeat::Daily),
                    wake_repeat::display_name(wake_repeat::Repeat::Weekdays),
                    wake_repeat::display_name(wake_repeat::Repeat::Weekly)};
    // 选择器索引先过一次 from_index → index_of 归一化：越界值会让 draw_segmented 把选中格
    // 画到控件外，这里兜住（与 from_index 的容错策略一致）。
    const wake_repeat::Repeat mode =
        wake_repeat::from_index(fc.state().wake_repeat_sel);
    repeat.selected = wake_repeat::index_of(mode);
    // 悬停格：四格各是一个命令，命中表里没有它们的 BtnState，这里把 hover_id 换算成下标
    // （不换算就完全看不出这排格子能点）。
    const Cmd hover = fc.hover_id();
    repeat.hover = hover == CMD_WAKE_REPEAT_ONCE      ? 0
                   : hover == CMD_WAKE_REPEAT_DAILY   ? 1
                   : hover == CMD_WAKE_REPEAT_WEEKDAY ? 2
                   : hover == CMD_WAKE_REPEAT_WEEKLY  ? 3
                                                      : -1;
    repeat.rect = RectF(l.x + 68, y + 48, seg_w * 4, 28);
    for (int i = 0; i < 4; ++i) {
      const Cmd cmd = i == 0   ? CMD_WAKE_REPEAT_ONCE
                      : i == 1 ? CMD_WAKE_REPEAT_DAILY
                      : i == 2 ? CMD_WAKE_REPEAT_WEEKDAY
                               : CMD_WAKE_REPEAT_WEEKLY;
      fc.register_hit(RectF(repeat.rect.x + seg_w * i, repeat.rect.y, seg_w, repeat.rect.h), cmd);
    }
    render::draw_segmented(*canvas, repeat);
  }
  {
    // 第三行：「每周」的周几勾选（左）+ 重复次数（右）+ 情形说明（中间，放不下就省略）。
    // 最小窗口宽度下内容区只有约 472 逻辑单位：勾选 7×30 = 210、次数「标签 30 + 输入 56」，
    // 因此勾选从 l.x+68 起、次数右对齐，中间剩余的空间才交给说明文案（自右向左留位）。
    const wake_repeat::Repeat mode = wake_repeat::from_index(fc.state().wake_repeat_sel);
    const bool repeating = mode != wake_repeat::Repeat::Once;
    const float row_y = y + 84;
    float hint_left = l.x + 68;
    float hint_right = l.x + l.w - 20;

    if (mode == wake_repeat::Repeat::Weekly) {
      for (int i = 0; i < kWakeWeekdayCount; ++i) {
        const bool on = (fc.state().wake_repeat_weekdays & (1u << i)) != 0;
        const RectF cell(hint_left, row_y, 26, 28);
        const std::string label = wake_repeat::weekday_label(i);
        // 网格小格统一走 draw_toggle_cell（选中 / 未选中同一套几何、文字按格宽居中）。
        // 3.15.1 之前这里是「选中画 draw_chip（胶囊 + 10px 左内边距）、未选中画 x+8 的文本」，
        // 于是选中那格的文字比旁边偏右 2px 且形状变成胶囊 —— 就是用户看到的文字偏移。
        draw_canvas_toggle_cell(fc, cell, wake_weekday_cmd(i), label, on, std::string("周") + label);
        hint_left += 30;
      }
      hint_left += 12;
    }
    if (repeating) {
      // 「次数」输入框：56 → 64 宽（原来的宽度装不下提示文字），提示语也收短到「不限」——
      // 原来那句「留空或 0 = 不限」在这个宽度下会被控件边缘裁成半句，看着像文字错位。
      constexpr float kInputW = 64.0f;
      const RectF count_input(l.x + l.w - 20 - kInputW, row_y, kInputW, 28);
      render::draw_text(*canvas, "次数", count_input.x - 30, row_y, 5, p.text_secondary, true, 28);
      edit_fields::draw_frame(fc, "wake_repeat_count", count_input);
      hint_right = count_input.x - 30 - 12;
    }
    if (hint_right - hint_left > 60) {
      // 说明只留「这条日程会怎么走」这一件事：「不限」已经在输入框的提示里，
      // 再在句子里重复一遍会把整句挤成省略号（用户看到的「…删…」）。
      const std::string hint = repeating ? "到点后自动接着排下一次；删除即取消日程"
                                         : "一次性只在明天该时刻唤醒一次；要重复请选「每天 / 工作日 / 每周」";
      render::draw_text(*canvas, render::ellipsize(*canvas, hint, 5, hint_right - hint_left), hint_left, row_y, 5,
                p.text_tertiary, true, 28);
    }
  }
  y += 130;

  // 唤醒后保持清醒：定时唤醒到点后一段时间里阻止系统自动睡回去。
  // 这里改的是「之后布防的唤醒」用的默认时长；已经在途的保持清醒窗口不会因此延长或中断
  // （结束时刻在启动那一刻就冻结了，见 wake_keepawake.h 的 evaluate）。
  render::draw_card(*canvas, RectF(l.x, y, l.w, 88));
  render::draw_text(*canvas, "唤醒后保持清醒", l.x + 16, y + 10, 1, p.text_secondary);
  const int keep_remain = fc.keep_awake_remaining_sec();
  if (keep_remain > 0) {
    // 保持清醒中：右侧给一眼可见的剩余时长。本页属秒级动态页（paint_cadence 对 Wake
    // 为 second_ticker），秒数会随心跳跨秒自然刷新，无需额外 invalidate。
    const std::string status = "保持清醒中 · 剩余 " + fmt_countdown(keep_remain);
    const float tw = render::measure_text(*canvas, status, 5) + 20.0f;
    render::draw_chip(*canvas, RectF(l.x + l.w - 16 - tw, y + 8, tw, 22),
                      Chip{status, Tone::Accent});
  }
  render::draw_text(*canvas, "定时唤醒到点后阻止系统自动睡眠 / 休眠；显示器仍按原设置关闭", l.x + 16,
            y + 32, 5, p.text_tertiary);
  render::draw_text(*canvas, "保持（分钟，0 = 关闭）", l.x + 16, y + 56, 5, p.text_tertiary);
  RectF keep_input(l.x + l.w - 156, y + 50, 64, 28);
  edit_fields::draw_frame(fc, "wake_keep_min", keep_input);
  Button apply_keep;
  apply_keep.text = "应用";
  apply_keep.style = BtnStyle::Standard;
  apply_keep.rect = RectF(l.x + l.w - 84, y + 50, 68, 28);
  draw_canvas_command_button(fc, apply_keep, CMD_WAKE_SET_KEEP);
  y += 96;

  // 能力边界
  render::draw_card(*canvas, RectF(l.x, y, l.w, 198));
  render::draw_text(*canvas, "能力边界", l.x + 20, y + 12, 2, p.text_primary);
  const InfoBar bars[3] = {
      {"睡眠（S3）唤醒：固件 RTC 唤醒，几乎所有支持睡眠的机器都可用", "", Tone::Success,
       false, {}, {}},
      {"休眠（S4）唤醒：依赖 BIOS/固件支持 RTC wake from S4，部分台式机不支持", "",
       Tone::Caution, false, {}, {}},
      {"关机（S5）定时开机：软件无法实现，需在 BIOS 的 RTC Alarm 中设置", "", Tone::Danger,
       false, {}, {}},
  };
  float by = y + 40;
  for (const auto& b : bars) {
    InfoBar bar = b;
    bar.rect = RectF(l.x + 16, by, l.w - 32, 30);
    render::draw_info_bar(*canvas, bar);
    by += 36;
  }

  // ── 当前电源策略（3.9.5）──
  // 「powercfg /waketimers 能列出定时器」≠「到点会唤醒」：真正决定醒不醒的是当前电源方案的
  // RTCWAKE（且是交流/直流两套值，笔记本拔电后走 DC 那套）。结论由 display_host 后台线程
  // 探测（进入本页、插拔电源时各一次），判定与文案在 src/wake_policy.h。
  {
    const wake_policy::Advice& adv = fc.state().wake_policy;
    InfoBar bar;
    bar.title = adv.title;
    bar.desc = adv.desc;
    bar.tone = wake_policy_tone(adv.level);
    // 右侧给复制按钮留位（按钮 112 + 间隔 16），因此这条 InfoBar 比上面三条窄一点。
    bar.rect = RectF(l.x + 16, y + 142, l.w - 32 - 128, 48);
    render::draw_info_bar(*canvas, bar);

    Button copy_cmd;
    copy_cmd.text = adv.button;
    copy_cmd.icon = icons::COPY;
    copy_cmd.style = BtnStyle::Subtle;
    // 修复命令要管理员终端才生效 —— 这个前提光看剪贴板内容是看不出来的，写在提示里。
    copy_cmd.tooltip = adv.needs_fix ? "复制修复命令，需在管理员终端粘贴执行"
                                     : "复制该命令，可在终端直接执行";
    copy_cmd.rect = RectF(l.x + l.w - 16 - 112, y + 142 + 12, 112, 24);
    draw_canvas_command_button(fc, copy_cmd, CMD_WAKE_COPY_CMD);
  }
}

}  // namespace gui
