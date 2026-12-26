// 侧栏导航 + 四个内容页的绘制入口。
//
// 统一约定：
//   - 首参为每帧上下文（绘制目标 / 布局 / 命中表 / 数据快照 / hover），页面只读它的数据；
//   - 需要往状态里回写（例如记录「行下标 → 计划 id」映射）的页面额外收 UiState&；
//   - 页面不得就地改写 FrameContext 的布局 —— 需要滚动偏移的页面收的是布局副本。
#pragma once

#include <string>

#include "gui/frame_context.h"
#include "gui/icons.h"
#include "gui/render/controls.h"
#include "gui/ui_state.h"

namespace gui {

// ───────────────────────── 共享映射（原先各页面重复实现） ─────────────────────────

// 动作名 → 中文标签（"hibernate"|"sleep"|"wake"）
inline const char* action_label(const std::string& action) {
  if (action == "hibernate") return "休眠";
  if (action == "wake") return "唤醒";
  return "睡眠";
}

// 动作名 → 动作身份色下标：0=休眠 1=睡眠 2=唤醒（供 action_color() 使用）
inline int action_index(const std::string& action) {
  if (action == "hibernate") return 0;
  if (action == "wake") return 2;
  return 1;
}

// 动作名 → 图标 path
inline const char* action_icon(const std::string& action) {
  if (action == "wake") return icons::WAKE;
  if (action == "hibernate") return icons::MOON;
  return icons::POWER;
}

// 计划状态 → 徽章文案与色调
struct StatusChip {
  const char* text = "";
  Tone tone = Tone::Neutral;
};

inline StatusChip status_chip(const std::string& status) {
  if (status == "fired") return {"已执行", Tone::Success};
  // late：到点时机器在睡，没能按时醒过来。**不能**显示成「已执行」——
  // 用户点过多少次唤醒都只看到「成功」，却发现机器根本没醒（2026-12-19 实机）。
  if (status == "late") return {"未按时唤醒", Tone::Caution};
  if (status == "cancelled") return {"已取消", Tone::Neutral};
  if (status == "armed") return {"已布防", Tone::Accent};
  if (status == "scheduled") return {"待执行", Tone::Accent};
  return {"已取消", Tone::Neutral};
}

// ───────────────────────── 网格小格（等宽方格开关） ─────────────────────────

// 「周几勾选」「时 / 分数字格」这类**等宽小格子**：注册命中 + 选中 / 悬停 / 常态三态，
// 文字一律按格宽居中。
//
// 为什么必须单独一条、不能复用 draw_chip 或页面的 option_cell：那两套是「标签 chip」，
// 语义是**左对齐 + 固定内边距**且选中态画成胶囊；套到等宽小格上会出现「选中那一格的文字
// 比旁边偏右 2px、形状还从方角变成胶囊」—— 3.15.1 用户报告的「每周下面的选择器文字偏移」
// 就是这个混用（唤醒页把 draw_chip 与手写 draw_text 各用了一半）。
// 两套视觉各司其职：标签 chip 用 draw_chip / option_cell，等宽网格格用本条。
//
// font 由调用方给（网格里一般用小号 5）；tooltip 传空串即不挂提示。
inline void draw_toggle_cell(FrameContext& fc, const RectF& r, Cmd id, const std::string& text,
                             bool selected, const std::string& tooltip = {}, int font = 5) {
  fc.register_hit(r, id, tooltip);
  const Palette& p = fc.palette();
  void* gfx = fc.gfx();
  const bool hovered = fc.hover_id() == id;
  const bool pressed = hovered && fc.pressed_id() == id;
  if (selected) {
    fill_rounded_safe(gfx, r, p.accent_subtle, 4);
    if (pressed) fill_rounded_safe(gfx, r, p.control_press, 4);
  } else if (hovered) {
    fill_rounded_safe(gfx, r, pressed ? p.control_press : p.control_hover, 4);
  }
  draw_rounded_stroke(gfx, r,
                      selected ? p.accent : (hovered ? p.stroke_strong : p.stroke_control), 4);
  draw_text(gfx, text, r.x + (r.w - measure_text(text, font)) / 2.0f, r.y, font,
            selected ? p.accent : p.text_primary, true, r.h);
}

// 迁移中的页面用这条：与 draw_toggle_cell 同几何、同三态，绘制走 Canvas。
inline void draw_canvas_toggle_cell(FrameContext& fc, const RectF& r, Cmd id,
                                    const std::string& text, bool selected,
                                    const std::string& tooltip = {}, int font = 5) {
  fc.register_hit(r, id, tooltip);
  const Palette& p = fc.palette();
  render::Canvas* canvas = fc.canvas();
  const bool hovered = fc.hover_id() == id;
  const bool pressed = hovered && fc.pressed_id() == id;
  if (selected) {
    canvas->fill_rounded_rect(render::CanvasRect(r.x, r.y, r.w, r.h), p.accent_subtle, 4);
    if (pressed) {
      canvas->fill_rounded_rect(render::CanvasRect(r.x, r.y, r.w, r.h), p.control_press, 4);
    }
  } else if (hovered) {
    canvas->fill_rounded_rect(render::CanvasRect(r.x, r.y, r.w, r.h),
                              pressed ? p.control_press : p.control_hover, 4);
  }
  canvas->stroke_rounded_rect(render::CanvasRect(r.x, r.y, r.w, r.h),
                              selected ? p.accent : (hovered ? p.stroke_strong : p.stroke_control),
                              4, 1.0f);
  const float tw = canvas->measure_text(text, static_cast<render::FontRole>(font)).width;
  render::draw_text(*canvas, text, r.x + (r.w - tw) / 2.0f, r.y, font,
                    selected ? p.accent : p.text_primary, true, r.h);
}

// 「注册命中 → 按 hover 绘制」三连。原先这四行模板在四个页面里重复了约 30 次。
// 禁用态（btn.enabled == false）不注册命中：命中表里的目标会一直留到下一帧，
// 若照旧注册，点上去仍会派发命令（例如软件页已停用配置的「启动/关闭」按钮）。
// 副作用是禁用按钮不会有悬浮提示 —— 这是刻意的取舍：为了提示而注册命中，会把
// 「点了没反应」变成「点了误触发」，代价更大；禁用原因改由按钮文案与相邻的「启停」
// 提示表达。后续若要给禁用按钮补提示，请另设一条不参与点击派发的通道，不要放开这里。
//
// btn.tooltip 在这里透传进命中表：提示文案必须与命中矩形同源，页面侧无需再管提示状态。
inline void draw_command_button(FrameContext& fc, const Button& btn, Cmd id) {
  if (!btn.enabled) {
    draw_button(fc.gfx(), btn, BtnState::Disabled);
    return;
  }
  fc.register_hit(btn.rect, id, btn.tooltip);
  const BtnState state = (fc.pressed_id() == id && fc.hover_id() == id) ? BtnState::Press
                         : fc.hover_id() == id ? BtnState::Hover
                                               : BtnState::Normal;
  draw_button(fc.gfx(), btn, state);
}

// 迁移中的页面用这条：绘制走 FrameContext 的 Canvas 后端，命中/禁用语义与上面一致。
inline void draw_canvas_command_button(FrameContext& fc, const Button& btn, Cmd id) {
  render::Canvas* canvas = fc.canvas();
  if (!btn.enabled) {
    render::draw_button(*canvas, btn, BtnState::Disabled);
    return;
  }
  fc.register_hit(btn.rect, id, btn.tooltip);
  const BtnState state = (fc.pressed_id() == id && fc.hover_id() == id) ? BtnState::Press
                         : fc.hover_id() == id ? BtnState::Hover
                                               : BtnState::Normal;
  render::draw_button(*canvas, btn, state);
}

// ───────────────────────── 绘制入口 ─────────────────────────

// 左侧导航（含折叠按钮、计划角标、唤醒提示点）。3.14.0 起要读 UiState：计划中心的角标
// 是**两类来源**（电源 + 软件）的待执行合计，软件那一半在程序托管状态里。
void draw_page_nav(FrameContext& fc, const UiState& st);

void draw_page_home(FrameContext& fc);
void draw_remote_controls(FrameContext& fc, float x, float y);

// 计划中心页（3.14.0 取代原计划页）。收 UiState& 是为了回写「行下标 → (来源, 计划 id)」
// （行内取消用，与显示页回写滑块轨迹同一约定）；page_layout 是**已减去滚动偏移**的布局副本
// （本页可滚动），返回值是内容底部，供 on_paint 计算滚动范围。
float draw_page_plan_center(FrameContext& fc, UiState& st, const Layout& page_layout);

void draw_page_wake(FrameContext& fc);

// 软件配置和软件联动工作区共享页面滚动坐标，返回内容底部。
float draw_page_programs(FrameContext& fc, UiState& st, const Layout& page_layout);

// 时间节点模型使用毫秒，界面使用秒。最多显示三位小数，无损回显既有毫秒配置。
inline std::string pipeline_seconds_text(int milliseconds) {
  std::string text = std::to_string(milliseconds / 1000);
  const int remainder = milliseconds % 1000;
  if (remainder > 0) {
    std::string fraction = std::to_string(1000 + remainder).substr(1);
    while (fraction.back() == '0') fraction.pop_back();
    text += "." + fraction;
  }
  return text;
}

// 设置页。page_layout 必须是「已减去滚动偏移」的布局副本（本函数不会改写调用方的布局）。
// 返回内容底部（同一个滚动坐标系），供 on_paint 计算滚动范围。
float draw_page_settings(FrameContext& fc, const Layout& page_layout);

// 显示与音量页。收 UiState& 是为了回写「本帧两条滑块的轨迹矩形」（拖拽换算用，
// 与 draw_page_plans 回写 plans_visible_ids 同一约定）；page_layout 同样是
// 已减去滚动偏移的副本，返回内容底部供滚动范围计算。
float draw_page_display(FrameContext& fc, UiState& st, const Layout& page_layout);

// 性能监控页（3.20.0）。三个约定与本文件其余页面一致：
//   · 本页**不做任何系统调用** —— 采样由 metrics_host 的后台线程完成，页面只读快照；
//   · 收 UiState& 是为了回写「本帧榜单行 → pid + 名字」（行内「结束」按行下标取回，
//     与 plans_visible_ids 同一约定：命中表是上一帧产物，必须与绘制同源）；
//   · page_layout 是已减去滚动偏移的副本，返回内容底部供滚动范围计算。
float draw_page_metrics(FrameContext& fc, UiState& st, const Layout& page_layout);

// 「截图」页（3.23.0）。收 UiState& 是因为热键录制行要读/写同一份录制状态
// （hotkey_recording / hotkey_recording_trigger），与设置页共用。
// page_layout 同样是已减去滚动偏移的副本，返回内容底部供滚动范围计算。
float draw_page_screenshot(FrameContext& fc, UiState& st, const Layout& page_layout);

}  // namespace gui
