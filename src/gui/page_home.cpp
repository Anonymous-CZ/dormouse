// 主页：告警 InfoBar → Hero 状态舞台 → 快捷休眠 → 唤醒定时器 → 系统信息。
#include "gui/pages.h"

#include <string>

#include "gui/cloud_link.h"
#include "power.h"
#include "timeutil.h"
#include "version.h"

namespace gui {

void draw_remote_controls(FrameContext& fc, float x, float y) {
  const auto& palette = fc.palette();
  const bool configured = HIBERNATE_CTL_SUPABASE_URL[0] && HIBERNATE_CTL_SUPABASE_KEY[0];
  draw_text(fc.gfx(), "远程音量", x, y, 2, palette.text_primary);
  draw_text(fc.gfx(), configured ? cloud_link::status_text() : "离线模式 · 未配置云端服务",
            x, y + 26, 5, palette.text_secondary);
  Button pair;
  pair.text = "从剪贴板配对";
  pair.tooltip = "先在自己的网页账号中生成并复制一次性配对码";
  pair.style = BtnStyle::Accent;
  pair.enabled = configured;
  pair.rect = RectF(x, y + 52, 112, 30);
  draw_command_button(fc, pair, CMD_SET_PAIR_DEVICE);
  Button disable;
  disable.text = "关闭远程";
  disable.style = BtnStyle::Standard;
  disable.enabled = configured;
  disable.rect = RectF(x + 120, y + 52, 84, 30);
  draw_command_button(fc, disable, CMD_SET_DISABLE_REMOTE);
}

void draw_page_home(FrameContext& fc) {
  const Palette& p = fc.palette();
  const Layout& l = fc.layout();
  void* gfx = fc.gfx();
  float y = l.y;
  const float w = l.w;
  const int64_t now = now_ms();

  // ── 告警 InfoBar（会话内可关闭） ──
  if (!fc.hibernate_allowed() && !fc.state().dismiss_hibernate_warn) {
    InfoBar bar;
    bar.title = "系统未启用休眠";
    bar.desc = "休眠动作将退化为睡眠。可运行 powercfg /hibernate on 开启。";
    bar.tone = Tone::Caution;
    bar.closable = true;
    bar.rect = RectF(l.x, y, w, 48);
    bar.close_rect = RectF(l.x + w - 36, y + 12, 24, 24);
    bar.close_hover = (fc.hover_id() == CMD_DISMISS_HIB_WARN);
    fc.register_hit(bar.close_rect, CMD_DISMISS_HIB_WARN);
    draw_info_bar(gfx, bar);
    y += 56;
  }

  // ── Hero 状态舞台 ──
  const auto next = next_active_from(fc.schedules());
  draw_card(gfx, RectF(l.x, y, w, 150));
  const float cx = l.x + 28;
  const float cy = y + 26;
  if (next) {
    draw_text(gfx, "下一个事件", cx, cy, 1, p.text_secondary);
    const std::string label =
        std::string(action_label(next->action)) + " " +
        (next->label.empty() ? std::string() : "· " + next->label);
    draw_text(gfx, label, cx, cy + 20, 2, action_color(action_index(next->action)));
    int64_t remain = next->due_at_ms - now;
    if (remain < 0) remain = 0;
    draw_text(gfx, fmt_countdown(remain / 1000), cx, cy + 46, 4, p.text_primary);
    draw_text(gfx, next->due_at_local + " 触发", cx, cy + 104, 5, p.text_tertiary);
  } else {
    draw_text(gfx, "电脑将保持唤醒", cx, cy + 8, 2, p.text_primary);
    draw_text(gfx, "没有待执行的计划。创建一个定时休眠，或设置明早自动唤醒。",
              cx, cy + 38, 0, p.text_secondary);
    // 空态快捷入口。注意用 CMD_HOME_HERO_HIB30 而非 CMD_HOME_HIB30：
    // 它与下方快捷卡的「30 分钟」会同时出现，共用一个 ID 会让 hover 时两处一起高亮。
    Button b1;
    b1.text = "30 分钟后休眠";
    b1.icon = icons::MOON;
    b1.style = BtnStyle::Accent;
    b1.rect = RectF(cx, cy + 66, 150, 34);
    draw_command_button(fc, b1, CMD_HOME_HERO_HIB30);
    Button b2;
    b2.text = "设置唤醒";
    b2.icon = icons::CLOCK;
    b2.style = BtnStyle::Standard;
    b2.rect = RectF(cx + 162, cy + 66, 120, 34);
    draw_command_button(fc, b2, CMD_HOME_SET_WAKE);
  }
  y += 158;

  // ── 快捷休眠 ──
  draw_card(gfx, RectF(l.x, y, w, 108));
  draw_text(gfx, "快捷休眠", l.x + 20, y + 14, 2, p.text_primary);

  static const char* kPresets[] = {"30 分钟", "1 小时", "2 小时"};
  static const Cmd kPresetCmds[] = {CMD_HOME_HIB30, CMD_HOME_HIB60, CMD_HOME_HIB120};
  float bx = l.x + 20;
  for (int i = 0; i < 3; ++i) {
    Button b;
    b.text = kPresets[i];
    b.style = BtnStyle::Standard;
    b.rect = RectF(bx, y + 46, 90, 32);
    draw_command_button(fc, b, kPresetCmds[i]);
    bx += 100;
  }

  draw_hline(gfx, l.x + w - 260, l.x + w - 20, y + 54, p.stroke_control);
  draw_text(gfx, "立即执行（10 秒倒计时）", l.x + w - 250, y + 14, 1, p.text_secondary);
  Button now_hib;
  now_hib.text = "立即休眠";
  now_hib.icon = icons::POWER;
  now_hib.style = BtnStyle::Danger;
  now_hib.rect = RectF(l.x + w - 250, y + 46, 110, 32);
  draw_command_button(fc, now_hib, CMD_HOME_NOW_HIB);
  Button now_sleep;
  now_sleep.text = "立即睡眠";
  now_sleep.style = BtnStyle::Danger;
  now_sleep.rect = RectF(l.x + w - 130, y + 46, 110, 32);
  draw_command_button(fc, now_sleep, CMD_HOME_NOW_SLEEP);
  y += 116;

  // ── 唤醒定时器 ──
  // 多条并存（3.10.0）时这里给的是**最近一条**的倒计时 + 总条数，撤销按钮走同一个
  // 撤销全部确认对话框（见 overlays.cpp 的 DlgKind::Disarm）。
  const auto wake = fc.wake();
  const int armed = fc.armed_wake_count();
  draw_card(gfx, RectF(l.x, y, w, 88));
  draw_text(gfx, "唤醒定时器", l.x + 20, y + 14, 2, p.text_primary);
  if (wake) {
    int64_t remain = wake->first - now;
    if (remain < 0) remain = 0;
    draw_text(gfx,
              armed > 1 ? ("已布防 " + std::to_string(armed) + " 条 · 下方是最早到点的一条")
                        : "已布防 · 固件 RTC 已注册，到点自动开机",
              l.x + 20, y + 40, 0, p.text_secondary);
    draw_text(gfx, fmt_countdown(remain / 1000), l.x + w - 200, y + 24, 4, p.caution);
    Button disarm;
    disarm.text = armed > 1 ? "撤销全部" : "撤销唤醒";
    disarm.style = BtnStyle::Standard;
    disarm.rect = RectF(l.x + w - 120, y + 22, 100, 30);
    draw_command_button(fc, disarm, CMD_HOME_WAKE_DISARM);
  } else {
    draw_text(gfx, "未布防 · 尚未设置唤醒定时器", l.x + 20, y + 40, 0, p.text_secondary);
    Button in_8h;
    in_8h.text = "8 小时后唤醒";
    in_8h.style = BtnStyle::Accent;
    in_8h.rect = RectF(l.x + w - 310, y + 22, 130, 30);
    draw_command_button(fc, in_8h, CMD_HOME_WAKE_8H);
    Button at_8;
    at_8.text = "明早 08:00";
    at_8.style = BtnStyle::Standard;
    at_8.rect = RectF(l.x + w - 170, y + 22, 120, 30);
    draw_command_button(fc, at_8, CMD_HOME_WAKE_TMR8);
  }
  y += 96;

  draw_card(gfx, RectF(l.x, y, w, 110));
  draw_text(gfx, "系统信息", l.x + 20, y + 14, 2, p.text_primary);
  draw_text(gfx, "本机时间  " + timeutil::fmt_local(now, power::local_offset_ms()),
            l.x + 20, y + 44, 0, p.text_secondary);
  draw_text(gfx, "休眠功能  " + std::string(fc.hibernate_allowed() ? "已启用"
                                                                  : "未启用（退化为睡眠）"),
            l.x + 20, y + 66, 0, p.text_secondary);
  draw_remote_controls(fc, l.x + w / 2 + 20, y + 14);
}

}  // namespace gui
