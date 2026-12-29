// 主页：告警 InfoBar → 快捷唤醒 → 快捷休眠 → 唤醒后保持电脑不休眠 → 系统信息。
#include "gui/pages.h"

#include <string>

#include "gui/cloud_link.h"
#include "gui/home_status.h"
#include "gui/home_presets.h"
#include "power.h"
#include "timeutil.h"
#include "version.h"
#include "wake_keepawake.h"

namespace gui {

void draw_remote_controls(FrameContext& fc, float x, float y) {
  const auto& palette = fc.palette();
  const bool configured = DORMOUSE_SUPABASE_URL[0] && DORMOUSE_SUPABASE_KEY[0];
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

namespace {

// 一列六个等宽预设按钮（快捷唤醒 / 快捷休眠 / 保持清醒共用同一套列宽）。
// 列宽随内容区宽度自适应：侧栏改窄后内容区更宽，按钮不必继续缩在左半段。
float preset_width(float content_w) {
  return (content_w - 40.0f - 8.0f * (home_presets::kPresetCount - 1)) /
         static_cast<float>(home_presets::kPresetCount);
}

void draw_preset_button(FrameContext& fc, const RectF& rect, const char* text, Cmd cmd,
                        bool active = false) {
  Button b;
  b.text = text;
  b.style = active ? BtnStyle::Accent : BtnStyle::Standard;
  b.rect = rect;
  draw_command_button(fc, b, cmd);
}

constexpr float kWarningStep = 56;
constexpr float kPresetStep = 140;
constexpr float kKeepStep = 152;

void draw_wake_status(FrameContext& fc, float y, int64_t now) {
  const auto& l = fc.layout();
  const auto wake = fc.wake();
  const int armed = fc.armed_wake_count();
  std::string status = "未布防";
  if (armed > 0 && wake) {
    const int64_t remain = wake->first > now ? wake->first - now : 0;
    status = "已布防 " + std::to_string(armed) + " 条 · 剩余 " + fmt_countdown(remain / 1000);
  }
  draw_text(fc.gfx(), status, l.x + l.w - 20 - measure_text(status, 5), y + 18, 5,
            armed > 0 && wake ? fc.palette().accent : fc.palette().text_tertiary);
}

void draw_hibernate_status(FrameContext& fc, float y, const home_status::Pending& pending) {
  const auto& l = fc.layout();
  const std::string status = home_status::hibernate_status_text(pending);
  draw_text(fc.gfx(), status, l.x + l.w - 20 - measure_text(status, 5), y + 18, 5,
            pending.count > 0 ? fc.palette().accent : fc.palette().text_tertiary);
}

void draw_keep_status(FrameContext& fc, float y, int remain) {
  draw_text(fc.gfx(), "保持中 · 剩余 " + fmt_countdown(remain), fc.layout().x + 20, y + 100,
            5, fc.palette().accent, true, 30);
}

void draw_clock(FrameContext& fc, float y, int64_t now) {
  draw_text(fc.gfx(), "本机时间  " + timeutil::fmt_local(now, power::local_offset_ms()),
            fc.layout().x + 20, y + 44, 0, fc.palette().text_secondary);
}

}  // namespace

RectF refresh_home_times(FrameContext& fc) {
  const auto& l = fc.layout();
  const auto now = now_ms();
  const bool warning = !fc.hibernate_allowed() && !fc.state().dismiss_hibernate_warn;
  const float wake_y = l.y + (warning ? kWarningStep : 0);
  const float hib_y = wake_y + kPresetStep;
  const float keep_y = hib_y + kPresetStep;
  const float info_y = keep_y + kKeepStep;
  // 两套主题的卡片内部都是实色。仅擦除数字所在行，避开圆角、描边和下一行按钮。
  const auto clear = [&](const RectF& r) { fill_rect(fc.gfx(), r, fc.palette().surface_card); };
  float top = info_y + 42;
  float right = l.x + l.w / 2;
  clear(RectF(l.x + 16, top, l.w / 2 - 16, 23));
  draw_clock(fc, info_y, now);
  if (const int remain = fc.keep_awake_remaining_sec(); remain > 0) {
    top = keep_y + 99;
    clear(RectF(l.x + 16, top, l.w / 2 - 16, 32));
    draw_keep_status(fc, keep_y, remain);
  }
  const auto clear_header = [&](float y) {
    top = y + 14;
    right = l.x + l.w - 12;
    clear(RectF(l.x + 140, top, l.w - 152, 26));
  };
  const auto pending = home_status::pending_hibernate(fc.schedules(), now);
  if (pending.count > 0) {
    clear_header(hib_y);
    draw_hibernate_status(fc, hib_y, pending);
  }
  if (fc.wake()) {
    clear_header(wake_y);
    draw_wake_status(fc, wake_y, now);
  }
  return RectF(l.x + 12, top - 2, right - l.x - 10, info_y + 69 - top);
}

void draw_page_home(FrameContext& fc) {
  const Palette& p = fc.palette();
  const Layout& l = fc.layout();
  void* gfx = fc.gfx();
  float y = l.y;
  const float w = l.w;
  const int64_t now = now_ms();
  const float preset_w = preset_width(w);
  constexpr float kPresetGap = 8.0f;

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
    y += kWarningStep;
  }

  // ── 快捷唤醒 ──
  // 第一栏给最常用的六个唤醒快捷 preset（8h / 12h / 16h / 明早 8·9·10 点），
  // 「设置唤醒」另起一行（进入唤醒页做自定义）。
  {
    draw_card(gfx, RectF(l.x, y, w, 132));
    draw_text(gfx, "快捷唤醒", l.x + 20, y + 14, 2, p.text_primary);

    const auto wake = fc.wake();
    const int armed = fc.armed_wake_count();
    draw_wake_status(fc, y, now);

    for (int i = 0; i < home_presets::kPresetCount; ++i) {
      const RectF r(l.x + 20 + static_cast<float>(i) * (preset_w + kPresetGap), y + 44, preset_w,
                    32);
      draw_preset_button(fc, r, home_presets::kWakeLabels[i], home_wake_preset_cmd(i));
    }

    Button set_wake;
    set_wake.text = "设置唤醒";
    set_wake.icon = icons::CLOCK;
    set_wake.style = BtnStyle::Standard;
    set_wake.rect = RectF(l.x + 20, y + 84, 120, 30);
    set_wake.tooltip = "打开唤醒页，自定义倒计时、定点时刻与重复方式";
    draw_command_button(fc, set_wake, CMD_HOME_SET_WAKE);

    if (wake) {
      Button disarm;
      disarm.text = armed > 1 ? "撤销全部" : "撤销唤醒";
      disarm.style = BtnStyle::Standard;
      disarm.rect = RectF(l.x + w - 20 - 100, y + 84, 100, 30);
      draw_command_button(fc, disarm, CMD_HOME_WAKE_DISARM);
    }
  }
  y += kPresetStep;

  // ── 快捷休眠 ──
  // 六个分钟档位并排；「立即休眠」在左下（旧的「立即睡眠」按钮与倒计时提示已移除）。
  // 右下与快捷唤醒同形态：有待执行休眠计划时显示「撤销休眠」，标题右侧显示条数与倒计时。
  {
    draw_card(gfx, RectF(l.x, y, w, 132));
    draw_text(gfx, "快捷休眠", l.x + 20, y + 14, 2, p.text_primary);
    const auto pending = home_status::pending_hibernate(fc.schedules(), now);
    draw_hibernate_status(fc, y, pending);
    for (int i = 0; i < home_presets::kPresetCount; ++i) {
      const RectF r(l.x + 20 + static_cast<float>(i) * (preset_w + kPresetGap), y + 44, preset_w,
                    32);
      draw_preset_button(fc, r, home_presets::kMinuteLabels[i], home_hib_preset_cmd(i));
    }
    Button now_hib;
    now_hib.text = "立即休眠";
    now_hib.icon = icons::POWER;
    now_hib.style = BtnStyle::Danger;
    now_hib.rect = RectF(l.x + 20, y + 84, 110, 30);
    draw_command_button(fc, now_hib, CMD_HOME_NOW_HIB);

    if (pending.count > 0) {
      Button disarm;
      disarm.text = pending.count > 1 ? "撤销全部" : "撤销休眠";
      disarm.style = BtnStyle::Standard;
      disarm.rect = RectF(l.x + w - 20 - 100, y + 84, 100, 30);
      disarm.tooltip = pending.count > 1 ? "撤销全部待执行的休眠计划"
                                         : "撤销待执行的休眠计划，到点不会进入休眠";
      draw_command_button(fc, disarm, CMD_HOME_HIB_DISARM);
    }
  }
  y += kPresetStep;

  // ── 唤醒后保持电脑不休眠（快捷配置） ──
  // 与「唤醒页 → 唤醒后保持清醒」是同一条生效值（wake_keepawake::default_minutes）：
  // 这里的选择同样只影响之后布防的唤醒，在途窗口的结束时刻已经冻结。
  {
    const int keep_min = wake_keepawake::default_minutes();
    const int keep_remain = fc.keep_awake_remaining_sec();
    // 比旧版高 36：底部留一行给「保持中倒计时 + 撤销」。卡片高度固定，避免状态切换时
    // 下面的系统信息卡上下跳动。
    draw_card(gfx, RectF(l.x, y, w, 144));
    draw_text(gfx, "唤醒后保持电脑不休眠", l.x + 20, y + 12, 2, p.text_primary);

    const std::string current = "当前 " + std::to_string(keep_min) + " 分钟";
    draw_text(gfx, current, l.x + w - 20 - measure_text(current, 5), y + 16, 5,
              p.text_secondary);

    draw_text(gfx, "定时唤醒到点后阻止系统自动睡眠 / 休眠；对之后布防的唤醒生效",
              l.x + 20, y + 36, 5, p.text_tertiary);
    for (int i = 0; i < home_presets::kPresetCount; ++i) {
      const RectF r(l.x + 20 + static_cast<float>(i) * (preset_w + kPresetGap), y + 60, preset_w,
                    32);
      const int minutes = home_presets::kMinutes[i];
      draw_preset_button(fc, r, home_presets::kMinuteLabels[i], home_keep_preset_cmd(i),
                         minutes == keep_min);
    }

    if (keep_remain > 0) {
      draw_keep_status(fc, y, keep_remain);
      Button disarm;
      disarm.text = "撤销保持";
      disarm.style = BtnStyle::Standard;
      disarm.rect = RectF(l.x + w - 20 - 110, y + 100, 110, 30);
      disarm.tooltip = "结束本次保持不休眠；之后的唤醒仍按当前时长生效";
      draw_command_button(fc, disarm, CMD_HOME_KEEP_DISARM);
    } else {
      draw_text(gfx, "未保持", l.x + 20, y + 100, 5, p.text_tertiary, true, 30);
    }
  }
  y += kKeepStep;

  // ── 系统信息 ──
  draw_card(gfx, RectF(l.x, y, w, 110));
  draw_text(gfx, "系统信息", l.x + 20, y + 14, 2, p.text_primary);
  draw_clock(fc, y, now);
  draw_text(gfx, "休眠功能  " + std::string(fc.hibernate_allowed() ? "已启用"
                                                                  : "未启用（退化为睡眠）"),
            l.x + 20, y + 66, 0, p.text_secondary);
  draw_remote_controls(fc, l.x + w / 2 + 20, y + 14);
}

}  // namespace gui
