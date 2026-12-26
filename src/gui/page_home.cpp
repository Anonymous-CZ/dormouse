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
  render::Canvas* canvas = fc.canvas();
  const bool configured = DORMOUSE_SUPABASE_URL[0] && DORMOUSE_SUPABASE_KEY[0];
  canvas->draw_text("远程音量", x, y, render::FontRole::Title, palette.text_primary);
  canvas->draw_text(configured ? cloud_link::status_text() : "离线模式 · 未配置云端服务",
                    x, y + 26, render::FontRole::Small, palette.text_secondary);
  Button pair;
  pair.text = "从剪贴板配对";
  pair.tooltip = "先在自己的网页账号中生成并复制一次性配对码";
  pair.style = BtnStyle::Accent;
  pair.enabled = configured;
  pair.rect = RectF(x, y + 52, 112, 30);
  draw_canvas_command_button(fc, pair, CMD_SET_PAIR_DEVICE);
  Button disable;
  disable.text = "关闭远程";
  disable.style = BtnStyle::Standard;
  disable.enabled = configured;
  disable.rect = RectF(x + 120, y + 52, 84, 30);
  draw_canvas_command_button(fc, disable, CMD_SET_DISABLE_REMOTE);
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
  draw_canvas_command_button(fc, b, cmd);
}

}  // namespace

void draw_page_home(FrameContext& fc) {
  const Palette& p = fc.palette();
  const Layout& l = fc.layout();
  render::Canvas* canvas = fc.canvas();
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
    render::draw_info_bar(*canvas, bar);
    y += 56;
  }

  // ── 快捷唤醒 ──
  // 第一栏给最常用的六个唤醒快捷 preset（8h / 12h / 16h / 明早 8·9·10 点），
  // 「设置唤醒」另起一行（进入唤醒页做自定义）。
  {
    render::draw_card(*canvas, RectF(l.x, y, w, 132));
    canvas->draw_text("快捷唤醒", l.x + 20, y + 14, render::FontRole::Title, p.text_primary);

    const auto wake = fc.wake();
    const int armed = fc.armed_wake_count();
    std::string status;
    Color status_color = p.text_tertiary;
    if (armed > 0 && wake) {
      int64_t remain = wake->first - now;
      if (remain < 0) remain = 0;
      status = "已布防 " + std::to_string(armed) + " 条 · 剩余 " + fmt_countdown(remain / 1000);
      status_color = p.accent;
    } else {
      status = "未布防";
    }
    const float status_w = canvas->measure_text(status, render::FontRole::Small).width + 20.0f;
    render::draw_chip(*canvas, RectF(l.x + w - 20.0f - status_w, y + 14.0f, status_w, 22.0f),
                      Chip{status, armed > 0 ? Tone::Accent : Tone::Neutral});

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
    draw_canvas_command_button(fc, set_wake, CMD_HOME_SET_WAKE);

    if (wake) {
      Button disarm;
      disarm.text = armed > 1 ? "撤销全部" : "撤销唤醒";
      disarm.style = BtnStyle::Standard;
      disarm.rect = RectF(l.x + w - 20 - 100, y + 84, 100, 30);
      draw_canvas_command_button(fc, disarm, CMD_HOME_WAKE_DISARM);
    }
  }
  y += 140;

  // ── 快捷休眠 ──
  // 六个分钟档位并排；「立即休眠」在左下（旧的「立即睡眠」按钮与倒计时提示已移除）。
  // 右下与快捷唤醒同形态：有待执行休眠计划时显示「撤销休眠」，标题右侧显示条数与倒计时。
  {
    render::draw_card(*canvas, RectF(l.x, y, w, 132));
    canvas->draw_text("快捷休眠", l.x + 20, y + 14, render::FontRole::Title, p.text_primary);
    const auto pending = home_status::pending_hibernate(fc.schedules(), now);
    const std::string status = home_status::hibernate_status_text(pending);
    const float status_w = canvas->measure_text(status, render::FontRole::Small).width + 20.0f;
    render::draw_chip(*canvas, RectF(l.x + w - 20.0f - status_w, y + 14.0f, status_w, 22.0f),
                      Chip{status, pending.count > 0 ? Tone::Accent : Tone::Neutral});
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
    draw_canvas_command_button(fc, now_hib, CMD_HOME_NOW_HIB);

    if (pending.count > 0) {
      Button disarm;
      disarm.text = pending.count > 1 ? "撤销全部" : "撤销休眠";
      disarm.style = BtnStyle::Standard;
      disarm.rect = RectF(l.x + w - 20 - 100, y + 84, 100, 30);
      disarm.tooltip = pending.count > 1 ? "撤销全部待执行的休眠计划"
                                         : "撤销待执行的休眠计划，到点不会进入休眠";
      draw_canvas_command_button(fc, disarm, CMD_HOME_HIB_DISARM);
    }
  }
  y += 140;

  // ── 唤醒后保持电脑不休眠（快捷配置） ──
  // 与「唤醒页 → 唤醒后保持清醒」是同一条生效值（wake_keepawake::default_minutes）：
  // 这里的选择同样只影响之后布防的唤醒，在途窗口的结束时刻已经冻结。
  {
    const int keep_min = wake_keepawake::default_minutes();
    const int keep_remain = fc.keep_awake_remaining_sec();
    // 比旧版高 36：底部留一行给「保持中倒计时 + 撤销」。卡片高度固定，避免状态切换时
    // 下面的系统信息卡上下跳动。
    render::draw_card(*canvas, RectF(l.x, y, w, 144));
    canvas->draw_text("唤醒后保持电脑不休眠", l.x + 20, y + 12, render::FontRole::Title,
                      p.text_primary);

    const std::string current = "当前 " + std::to_string(keep_min) + " 分钟";
    canvas->draw_text(current,
                      l.x + w - 20 - canvas->measure_text(current, render::FontRole::Small).width,
                      y + 16, render::FontRole::Small, p.text_secondary);

    canvas->draw_text("定时唤醒到点后阻止系统自动睡眠 / 休眠；对之后布防的唤醒生效",
                      l.x + 20, y + 36, render::FontRole::Small, p.text_tertiary);
    for (int i = 0; i < home_presets::kPresetCount; ++i) {
      const RectF r(l.x + 20 + static_cast<float>(i) * (preset_w + kPresetGap), y + 60, preset_w,
                    32);
      const int minutes = home_presets::kMinutes[i];
      draw_preset_button(fc, r, home_presets::kMinuteLabels[i], home_keep_preset_cmd(i),
                         minutes == keep_min);
    }

    if (keep_remain > 0) {
      const std::string status = "保持中 · 剩余 " + fmt_countdown(keep_remain);
      canvas->draw_text(status, l.x + 20, y + 100, render::FontRole::Small, p.accent, true,
                        30);
      Button disarm;
      disarm.text = "撤销保持";
      disarm.style = BtnStyle::Standard;
      disarm.rect = RectF(l.x + w - 20 - 110, y + 100, 110, 30);
      disarm.tooltip = "结束本次保持不休眠；之后的唤醒仍按当前时长生效";
      draw_canvas_command_button(fc, disarm, CMD_HOME_KEEP_DISARM);
    } else {
      canvas->draw_text("未保持", l.x + 20, y + 100, render::FontRole::Small, p.text_tertiary,
                        true, 30);
    }
  }
  y += 152;

  // ── 系统信息 ──
  render::draw_card(*canvas, RectF(l.x, y, w, 110));
  canvas->draw_text("系统信息", l.x + 20, y + 14, render::FontRole::Title, p.text_primary);
  canvas->draw_text("本机时间  " + timeutil::fmt_local(now, power::local_offset_ms()),
                    l.x + 20, y + 44, render::FontRole::Body, p.text_secondary);
  canvas->draw_text("休眠功能  " + std::string(fc.hibernate_allowed() ? "已启用"
                                                                     : "未启用（退化为睡眠）"),
                    l.x + 20, y + 66, render::FontRole::Body, p.text_secondary);
  draw_remote_controls(fc, l.x + w / 2 + 20, y + 14);
}

}  // namespace gui
