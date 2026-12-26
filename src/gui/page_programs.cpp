#include "gui/pages.h"

#include <mutex>
#include <string>

#include "gui/edit_fields.h"

namespace gui {

namespace {

using automation_pipeline::NodeKind;
using automation_pipeline::TriggerKind;

const char* trigger_label(TriggerKind kind) {
  switch (kind) {
    case TriggerKind::Manual: return "手动运行";
    case TriggerKind::ProcessStart: return "软件启动";
    case TriggerKind::ProcessExit: return "软件退出";
    default: return "未知触发条件";
  }
}

const char* node_label(NodeKind kind) {
  switch (kind) {
    case NodeKind::Delay: return "等待";
    case NodeKind::StartProgram: return "启动软件";
    case NodeKind::StopProgram: return "关闭软件";
    case NodeKind::SetVolume: return "设置音量";
    case NodeKind::SetBrightness: return "设置亮度";
    case NodeKind::SoundLock: return "声音锁开关";
    case NodeKind::SoundLockLimit: return "声音锁限制强度";
    case NodeKind::RestoreSnapshot: return "恢复之前状态";
    case NodeKind::WaitGameExit: return "等待软件退出";
    case NodeKind::StopLeigod: return "暂停雷神时长";
    case NodeKind::PauseLeigod: return "暂停雷神时长";
    default: return "未知节点";
  }
}

std::string program_name(FrameContext& fc, const std::string& id) {
  if (id.empty()) return "未选择软件";
  for (const auto& profile : fc.program_profiles()) {
    if (profile.id == id) return profile.name + (profile.enabled ? "" : "（已停用）");
  }
  return "软件已删除（请重新选择）";
}

std::string node_description(FrameContext& fc, const automation_pipeline::Node& node) {
  std::string text = node_label(node.kind);
  if (automation_pipeline::detail::node_accepts_program_id(node.kind)) {
    text += " · " + program_name(fc, node.program_id);
  } else if (node.kind == NodeKind::SoundLock) {
    text += node.value == 1 ? " · 开启" : " · 关闭";
  } else if (node.kind == NodeKind::WaitGameExit && node.value == 0) {
    text += " · 不限时";
  } else if (node.kind == NodeKind::Delay || node.kind == NodeKind::WaitGameExit) {
    text += " · " + pipeline_seconds_text(node.value) + " 秒";
  } else if (automation_pipeline::detail::node_accepts_value(node.kind)) {
    text += " · " + std::to_string(node.value) + "%";
  }
  if (!node.enabled) text += "（已停用）";
  return text;
}

void pipeline_button(FrameContext& fc, const std::string& text, BtnStyle style, const RectF& rect,
                     Cmd command, bool enabled = true, const std::string& tip = {}) {
  const auto& clip = fc.content_clip();
  if (rect.y + rect.h <= clip.y || rect.y >= clip.y + clip.h) return;
  Button button{text, nullptr, style, enabled, rect, tip};
  draw_canvas_command_button(fc, button, command);
}

bool row_visible(FrameContext& fc, float y, float h) {
  const auto& clip = fc.content_clip();
  return y + h > clip.y && y < clip.y + clip.h;
}

float draw_node_editor(FrameContext& fc, UiState& st, const Layout& layout, float y) {
  auto& page = st.programs_page;
  const auto& node = page.node_draft;
  const auto& palette = fc.palette();
  render::Canvas* canvas = fc.canvas();
  const float x = layout.x + 18, w = layout.w - 36;
  render::draw_card(*canvas, RectF(layout.x, y, layout.w, 348));
  render::draw_text(*canvas, "编辑节点", x, y + 14, 2, palette.text_primary);
  render::draw_text(*canvas, "节点类型", x, y + 48, 1, palette.text_secondary);
  const float cell_w = (w - 16) / 3;
  int cell = 0;
  for (int i = 0; i < static_cast<int>(NodeKind::Unknown); ++i) {
    const auto kind = static_cast<NodeKind>(i);
    if (kind == NodeKind::StopLeigod) continue;  // Legacy configuration alias only.
    const int position = cell++;
    draw_canvas_toggle_cell(fc, RectF(x + (position % 3) * (cell_w + 8), y + 72 + (position / 3) * 34, cell_w, 28),
                     static_cast<Cmd>(CMD_PIPELINE_NODE_KIND_FIRST + i), node_label(kind), node.kind == kind);
  }
  if (automation_pipeline::detail::node_accepts_program_id(node.kind)) {
    render::draw_text(*canvas, "目标软件", x, y + 218, 1, palette.text_secondary);
    pipeline_button(fc, render::ellipsize(*canvas, program_name(fc, node.program_id), 1, w - 104), BtnStyle::Standard,
                    RectF(x + 78, y + 210, w - 78, 30), CMD_PIPELINE_NODE_PROGRAM, true,
                    "选择已启用的软件配置");
  } else if (automation_pipeline::detail::node_accepts_value(node.kind)) {
    const char* unit = "百分比（0~100）";
    if (node.kind == NodeKind::Delay) unit = "秒（1~86400）";
    else if (node.kind == NodeKind::WaitGameExit) unit = "超时秒（0 = 不限）";
    else if (node.kind == NodeKind::SoundLock) unit = "0 = 关闭，1 = 开启";
    else if (node.kind == NodeKind::SoundLockLimit) unit = "百分比（10~100）";
    render::draw_text(*canvas, unit, x, y + 218, 1, palette.text_secondary);
    edit_fields::draw_frame(fc, "pipeline_node_value", RectF(x + 174, y + 210, 120, 30));
  } else if (node.kind == NodeKind::PauseLeigod || node.kind == NodeKind::StopLeigod) {
    render::draw_text(*canvas, render::ellipsize(*canvas, "暂停雷神账号时长，不主动停止加速", 1, w),
              x, y + 218, 1, palette.text_secondary);
  }
  pipeline_button(fc, node.enabled ? "节点已启用" : "节点已停用", node.enabled ? BtnStyle::Accent : BtnStyle::Subtle,
                  RectF(x, y + 252, 112, 28), CMD_PIPELINE_NODE_ENABLED, true, "停用节点执行时将跳过");
  if (!page.pipeline_error.empty()) {
    render::draw_text(*canvas, render::ellipsize(*canvas, page.pipeline_error, 5, w), x, y + 286, 5, palette.danger);
  }
  pipeline_button(fc, "确定节点", BtnStyle::Accent, RectF(x + w - 184, y + 308, 90, 30), CMD_PIPELINE_NODE_SAVE);
  pipeline_button(fc, "取消", BtnStyle::Subtle, RectF(x + w - 86, y + 308, 86, 30), CMD_PIPELINE_NODE_CANCEL);
  return y + 348;
}

float draw_pipeline_editor(FrameContext& fc, UiState& st, const Layout& layout, float y) {
  auto& page = st.programs_page;
  const auto& draft = page.pipeline_draft;
  const auto& palette = fc.palette();
  render::Canvas* canvas = fc.canvas();
  if (page.node_form_open) return draw_node_editor(fc, st, layout, y);

  const float x = layout.x + 18, w = layout.w - 36;
  render::draw_card(*canvas, RectF(layout.x, y, layout.w, 238));
  render::draw_text(*canvas, "编辑流水线", x, y + 14, 2, palette.text_primary);
  pipeline_button(fc, "保存", BtnStyle::Accent, RectF(x + w - 174, y + 12, 82, 30), CMD_PIPELINE_SAVE);
  pipeline_button(fc, "取消", BtnStyle::Subtle, RectF(x + w - 84, y + 12, 84, 30), CMD_PIPELINE_CANCEL);
  render::draw_text(*canvas, "名称", x, y + 58, 1, palette.text_secondary);
  edit_fields::draw_frame(fc, "pipeline_name", RectF(x + 64, y + 51, w - 64, 30));
  render::draw_text(*canvas, "触发条件", x, y + 92, 1, palette.text_secondary);
  const float cell_w = (w - 12) / 3;
  for (int i = 0; i < static_cast<int>(TriggerKind::Unknown); ++i) {
    const auto kind = static_cast<TriggerKind>(i);
    draw_canvas_toggle_cell(fc, RectF(x + i * (cell_w + 6), y + 114, cell_w, 28),
                     static_cast<Cmd>(CMD_PIPELINE_TRIGGER_FIRST + i), trigger_label(kind), draft.trigger.kind == kind);
  }
  if (automation_pipeline::detail::trigger_accepts_program_id(draft.trigger.kind)) {
    render::draw_text(*canvas, "触发软件", x, y + 158, 1, palette.text_secondary);
    pipeline_button(fc, render::ellipsize(*canvas, program_name(fc, draft.trigger.program_id), 1, w - 100),
                    BtnStyle::Standard, RectF(x + 78, y + 150, w - 78, 30), CMD_PIPELINE_TRIGGER_PROGRAM, true,
                    "选择已启用的软件配置");
  }
  if (draft.trigger.kind == TriggerKind::ProcessStart) {
    pipeline_button(fc, draft.trigger.fire_if_already_running ? "已运行时也触发：开" : "已运行时也触发：关",
                    draft.trigger.fire_if_already_running ? BtnStyle::Accent : BtnStyle::Subtle,
                    RectF(x, y + 188, 174, 28), CMD_PIPELINE_FIRE_RUNNING, true,
                    "首次检测时软件已在运行，也执行一次流水线");
  }
  if (!page.pipeline_error.empty()) {
    render::draw_text(*canvas, render::ellipsize(*canvas, page.pipeline_error, 5, w), x, y + 219, 5, palette.danger);
  } else if (!draft.migration_error.empty()) {
    render::draw_text(*canvas, "迁移配置需要修复，保存后重新启用", x, y + 219, 5, palette.danger);
  }
  y += 250;
  render::draw_text(*canvas, "执行节点（按顺序执行）", layout.x, y + 6, 2, palette.text_primary);
  pipeline_button(fc, "新增节点", BtnStyle::Accent, RectF(layout.x + layout.w - 102, y, 102, 32), CMD_PIPELINE_NODE_NEW);
  y += 42;
  if (draft.nodes.empty()) {
    render::draw_card(*canvas, RectF(layout.x, y, layout.w, 68));
    render::draw_text(*canvas, "请添加等待、软件启停或系统设置等节点", x, y + 22, 1, palette.text_secondary);
    return y + 68;
  }
  for (size_t i = 0; i < draft.nodes.size(); ++i, y += 58) {
    if (!row_visible(fc, y, 50)) continue;
    if (page.visible_node_ids.size() >= kMaxVisibleRows) continue;
    const int row = static_cast<int>(page.visible_node_ids.size());
    const auto& node = draft.nodes[i];
    page.visible_node_ids.push_back(node.id);
    render::draw_card(*canvas, RectF(layout.x, y, layout.w, 50));
    render::draw_text(*canvas, render::ellipsize(*canvas, std::to_string(i + 1) + ". " + node_description(fc, node), 1, w - 220),
              x, y, 1, palette.text_primary, true, 50);
    const float action_x = x + w - 212;
    pipeline_button(fc, "编辑", BtnStyle::Subtle, RectF(action_x, y + 12, 48, 26), pipeline_node_row_cmd(row, kPipelineNodeRowEdit));
    pipeline_button(fc, "上移", BtnStyle::Subtle, RectF(action_x + 54, y + 12, 48, 26), pipeline_node_row_cmd(row, kPipelineNodeRowUp), i > 0);
    pipeline_button(fc, "下移", BtnStyle::Subtle, RectF(action_x + 108, y + 12, 48, 26), pipeline_node_row_cmd(row, kPipelineNodeRowDown), i + 1 < draft.nodes.size());
    pipeline_button(fc, "删除", BtnStyle::Danger, RectF(action_x + 162, y + 12, 50, 26), pipeline_node_row_cmd(row, kPipelineNodeRowDelete));
  }
  return y;
}

float draw_pipeline_workspace(FrameContext& fc, UiState& st, const Layout& layout, float y) {
  auto& page = st.programs_page;
  page.visible_pipeline_ids.clear();
  page.visible_node_ids.clear();
  if (page.pipeline_form_open) return draw_pipeline_editor(fc, st, layout, y);
  const auto& palette = fc.palette();
  render::Canvas* canvas = fc.canvas();
  pipeline_button(fc, "新增流水线", BtnStyle::Accent, RectF(layout.x, y, 126, 32), CMD_PIPELINE_NEW);
  y += 44;
  const auto& pipelines = st.pipelines.store.pipelines;
  if (pipelines.empty()) {
    render::draw_card(*canvas, RectF(layout.x, y, layout.w, 88));
    render::draw_text(*canvas, "还没有软件联动流水线", layout.x + 18, y + 16, 2, palette.text_primary);
    render::draw_text(*canvas, "新增流水线，选择触发条件并按顺序配置动作", layout.x + 18, y + 48, 1, palette.text_secondary);
    return y + 88;
  }
  std::vector<std::string> enabled_ids;
  for (const auto& profile : fc.program_profiles()) {
    if (profile.enabled) enabled_ids.push_back(profile.id);
  }
  for (const auto& pipeline : pipelines) {
    const float row_y = y;
    y += 138;
    if (!row_visible(fc, row_y, 130) || page.visible_pipeline_ids.size() >= kMaxVisibleRows) continue;
    const int row = static_cast<int>(page.visible_pipeline_ids.size());
    page.visible_pipeline_ids.push_back(pipeline.id);
    const float x = layout.x + 18, w = layout.w - 36;
    render::draw_card(*canvas, RectF(layout.x, row_y, layout.w, 130));
    const auto run = st.pipelines.runs.find(pipeline.id);
    const bool running = run != st.pipelines.runs.end() && run->second.status == "running";
    const bool valid = automation_pipeline::validate(pipeline, enabled_ids).ok && pipeline.migration_error.empty();
    render::draw_text(*canvas, render::ellipsize(*canvas, pipeline.name, 0, w - 122), x, row_y + 12, 0, palette.text_primary);
    render::draw_chip(*canvas, RectF(x + w - 64, row_y + 10, 64, 22),
              Chip{pipeline.enabled ? "已启用" : "已停用", pipeline.enabled ? Tone::Success : Tone::Neutral});
    std::string trigger = trigger_label(pipeline.trigger.kind);
    if (!pipeline.trigger.program_id.empty()) trigger += " · " + program_name(fc, pipeline.trigger.program_id);
    trigger += " · " + std::to_string(pipeline.nodes.size()) + " 个节点";
    render::draw_text(*canvas, render::ellipsize(*canvas, trigger, 1, w), x, row_y + 39, 1, palette.text_secondary);
    std::string status = valid ? "待运行" : "配置无效，请编辑修复";
    auto color = valid ? palette.text_tertiary : palette.danger;
    if (run != st.pipelines.runs.end()) {
      const auto& summary = run->second;
      if (summary.status == "running") { status = "执行中"; color = palette.accent; }
      else if (summary.status == "succeeded") { status = "执行成功"; color = palette.text_secondary; }
      else if (summary.status == "failed") { status = "执行失败"; color = palette.danger; }
      else if (summary.status == "cancelled") status = "已中断";
      for (size_t i = 0; i < pipeline.nodes.size(); ++i) {
        if (pipeline.nodes[i].id == summary.node_id) {
          status += " · " + std::to_string(i + 1) + "/" + std::to_string(pipeline.nodes.size()) + " " +
              node_description(fc, pipeline.nodes[i]);
          break;
        }
      }
      if (!summary.message.empty()) status += " · " + summary.message;
    }
    render::draw_text(*canvas, render::ellipsize(*canvas, status, 5, w), x, row_y + 65, 5, color);
    const float action_x = x + w - 224;
    pipeline_button(fc, running ? "运行中" : "运行", BtnStyle::Accent, RectF(action_x, row_y + 90, 56, 28),
                    pipeline_row_cmd(row, kPipelineRowRun), !running && pipeline.enabled && valid);
    pipeline_button(fc, "编辑", BtnStyle::Subtle, RectF(action_x + 62, row_y + 90, 48, 28), pipeline_row_cmd(row, kPipelineRowEdit));
    pipeline_button(fc, pipeline.enabled ? "停用" : "启用", BtnStyle::Standard, RectF(action_x + 116, row_y + 90, 48, 28),
                    pipeline_row_cmd(row, kPipelineRowToggle), pipeline.enabled || valid);
    pipeline_button(fc, "删除", BtnStyle::Danger, RectF(action_x + 170, row_y + 90, 54, 28), pipeline_row_cmd(row, kPipelineRowDelete), !running);
  }
  return y;
}

}  // namespace

float draw_page_programs(FrameContext& fc, UiState& st, const Layout& layout) {
  const Palette& palette = fc.palette();
  render::Canvas* canvas = fc.canvas();
  float y = layout.y;
  st.programs_page.visible_program_ids.clear();

  render::draw_text(*canvas, "软件控制", layout.x, y, 3, palette.text_primary);
  render::draw_text(*canvas, "管理本机软件配置与自动联动流水线", layout.x, y + 30, 1,
            palette.text_tertiary);
  y += 56;

  pipeline_button(fc, "软件配置", st.programs_page.pipelines_workspace ? BtnStyle::Subtle : BtnStyle::Accent,
                  RectF(layout.x, y, 112, 32), CMD_PROGRAMS_CONFIG);
  pipeline_button(fc, "软件联动", st.programs_page.pipelines_workspace ? BtnStyle::Accent : BtnStyle::Subtle,
                  RectF(layout.x + 122, y, 112, 32), CMD_PROGRAMS_PIPELINES);
  y += 48;
  if (st.programs_page.pipelines_workspace) return draw_pipeline_workspace(fc, st, layout, y);

  Button add_button;
  add_button.text = "新增软件";
  add_button.icon = icons::PLUS;
  add_button.style = BtnStyle::Accent;
  add_button.rect = RectF(layout.x, y, 112, 32);
  add_button.tooltip = "新增一条软件托管配置（路径、参数与关闭规则）";
  draw_canvas_command_button(fc, add_button, CMD_PROGRAM_NEW);
  y += 48;

  if (st.programs_page.form_open) {
    render::draw_card(*canvas, RectF(layout.x, y, layout.w, 520));
    const float form_x = layout.x + 18;
    float form_y = y + 14;
    render::draw_text(*canvas, st.programs_page.editing ? "编辑软件" : "新增软件", form_x, form_y, 2,
              palette.text_primary);
    form_y += 32;
    const auto field = [&](const char* label, const char* name, float width) {
      render::draw_text(*canvas, label, form_x, form_y + 6, 1, palette.text_secondary);
      RectF input(form_x + 92, form_y, width, 30);
      // 描边 / 命中 / 摆放统一走 edit_fields::draw_frame：它会在聚焦时把描边换成主色，
      // 并让「点框内留白」也能聚焦输入框。
      edit_fields::draw_frame(fc, name, input);
      form_y += 38;
    };
    field("名称", "program_name", 240);
    // 「选择」按钮右端与卡片内边距（18px）对齐，与 EXE 输入框之间留 16px 间距：
    // 原先写死 -64 会让按钮右端超出卡片右缘 8px，贴边且像是被裁掉了。
    constexpr float kBrowseWidth = 56.0f;
    constexpr float kBrowseGap = 16.0f;
    constexpr float kCardPad = 18.0f;
    constexpr float kLabelWidth = 92.0f;  // field() 里标签占位（输入框起始偏移）
    const float browse_x = layout.x + layout.w - kCardPad - kBrowseWidth;
    // 输入框宽度由按钮位置反推，避免按钮/内边距调整后两处数字各写一份而打架。
    const float path_width = (browse_x - kBrowseGap) - (form_x + kLabelWidth);
    field("EXE 路径", "program_executable_path", path_width);
    Button browse;
    browse.text = "选择";
    browse.icon = nullptr;
    browse.style = BtnStyle::Standard;
    browse.rect = RectF(browse_x, form_y - 38, kBrowseWidth, 30);
    browse.tooltip = "浏览选择 EXE，自动填充空白的名称/进程名/工作目录";
    draw_canvas_command_button(fc, browse, CMD_PROGRAM_SELECT);
    field("启动参数", "program_arguments", layout.w - 110);
    field("工作目录", "program_working_directory", layout.w - 110);
    field("进程名", "program_process_name", 240);
    field("窗口标题", "program_window_title", 240);
    // 单位写进标签（与设置页「拉取间隔（秒，最低 10）」同一写法）：字段本身只收数字，
    // 光看「关闭超时」不知道该填秒还是毫秒。
    // 宽度 124 是按 15px 字号（3.9.7 起输入框字号 13→15）下占位提示「1~30，默认 30」不截断
    // 定的：该提示约 99px + 左右各 8px 内边距 ≈ 115px，100 宽的框会被截成「1~30，默认 3…」。
    field("关闭超时（秒）", "program_graceful_timeout", 124);
    // 布尔项：开关在左、说明文字在右，整块（开关 + 文字）都是命中区。
    // 原先画的是「已/未 XXX」芯片 —— 芯片读起来像状态标签，不容易看出点一下能切换；
    // 换成开关后「当前值」与「可点击」两件事一眼可见。两列两行的排布保持不变。
    const auto toggle = [&](const char* label, bool value, Cmd command, const char* tip,
                            float x) {
      constexpr float kLabelGap = 8.0f;
      constexpr float kRowH = 28.0f;
      const float label_w = canvas->measure_text(label, render::FontRole::Body).width;
      const RectF hit(x, form_y, kSwitchTrackW + kLabelGap + label_w, kRowH);
      fc.register_hit(hit, command, tip);
      Switch sw;
      sw.on = value;
      sw.rect = RectF(x, form_y + (kRowH - kSwitchTrackH) / 2.0f, kSwitchTrackW,
                      kSwitchTrackH);
      const BtnState state = fc.hover_id() == command
                                 ? (fc.pressed_id() == command ? BtnState::Press : BtnState::Hover)
                                 : BtnState::Normal;
      render::draw_switch(*canvas, sw, state);
      render::draw_text(*canvas, label, x + kSwitchTrackW + kLabelGap, form_y, 0,
                palette.text_primary, true, kRowH);
    };
    toggle("提权启动", st.programs_page.elevate, CMD_PROGRAM_TOGGLE_ELEVATE,
           "启动时请求管理员权限（会弹出 UAC 确认）", form_x);
    toggle("允许强制关闭", st.programs_page.force_terminate, CMD_PROGRAM_TOGGLE_FORCE,
           "优雅关闭超时后强制结束进程；关闭则中止关闭流程", form_x + 160);
    form_y += 34;
    toggle("休眠前关闭", st.programs_page.close_before_hibernate,
           CMD_PROGRAM_TOGGLE_HIBERNATE, "进入休眠前先关闭该软件", form_x);
    toggle("睡眠前关闭", st.programs_page.close_before_sleep, CMD_PROGRAM_TOGGLE_SLEEP,
           "进入睡眠前先关闭该软件", form_x + 160);
    Button save;
    save.text = "保存";
    save.icon = icons::CHECK;
    save.style = BtnStyle::Accent;
    save.rect = RectF(layout.x + layout.w - 210, y + 478, 86, 30);
    save.tooltip = "保存并写入本机配置，重启后仍生效";
    draw_canvas_command_button(fc, save, CMD_PROGRAM_SAVE);
    Button cancel;
    cancel.text = "取消";
    cancel.style = BtnStyle::Subtle;
    cancel.rect = RectF(layout.x + layout.w - 112, y + 478, 86, 30);
    cancel.tooltip = "放弃本次修改，关闭表单";
    draw_canvas_command_button(fc, cancel, CMD_PROGRAM_CANCEL);
    if (!st.programs_page.error.empty()) {
      render::draw_text(*canvas, st.programs_page.error, form_x, y + 478, 5, palette.danger);
    }
    y += 536;
  }

  std::lock_guard<std::recursive_mutex> lock(st.programs.mutex);
  if (st.programs.store.profiles.empty()) {
    render::draw_card(*canvas, RectF(layout.x, y, layout.w, 88));
    render::draw_text(*canvas, "还没有软件配置", layout.x + 18, y + 16, 2, palette.text_primary);
    render::draw_text(*canvas, "新增软件后，可在此配置路径、参数和关闭规则", layout.x + 18, y + 48, 1,
              palette.text_tertiary);
    return y + 88;
  }

  for (const auto& profile : st.programs.store.profiles) {
    if (!row_visible(fc, y, 76) || st.programs_page.visible_program_ids.size() >= kMaxVisibleRows) {
      y += 84;
      continue;
    }
    const int row = static_cast<int>(st.programs_page.visible_program_ids.size());
    st.programs_page.visible_program_ids.push_back(profile.id);
    int launch_count = 0;
    for (const auto& launch : st.programs.store.launches) {
      if (launch.program_id == profile.id) ++launch_count;
    }
    int schedule_count = 0;
    for (const auto& schedule : st.programs.store.schedules) {
      if (schedule.program_id == profile.id) ++schedule_count;
    }

    // 整行可点（选中该软件）：悬停时给卡片叠一层底色，否则「点整行」这件事完全看不出来
    // —— 行内那 5 个按钮的 hover 只管按钮自己。
    render::draw_card(*canvas, RectF(layout.x, y, layout.w, 76), 8.0f,
              fc.hover_id() == program_row_cmd(row, kProgramRowSlotSelect));
    fc.register_hit(RectF(layout.x, y, layout.w, 76),
            program_row_cmd(row, kProgramRowSlotSelect));
    render::draw_text(*canvas, render::ellipsize(*canvas, profile.name, 0, layout.w - 300), layout.x + 18, y + 12, 0,
              palette.text_primary);
    render::draw_chip(*canvas, RectF(layout.x + 18, y + 40, 58, 22),
              Chip{profile.enabled ? "已启用" : "已停用",
                   profile.enabled ? Tone::Success : Tone::Neutral});
    render::draw_text(*canvas, "运行 " + std::to_string(launch_count) + " · 规则 " +
                  std::to_string(schedule_count),
              layout.x + 92, y + 44, 1, palette.text_secondary);
    render::draw_text(*canvas, "配置版本 " + std::to_string(profile.config_revision),
              layout.x + layout.w - 160, y + 18, 5, palette.text_tertiary);
    // 5 个按钮宽 54、间距 6，整组 294px。右端必须收在卡片内边距之内 ——
    // 原先写死 -270 会让整组比卡片右缘多出 24px，「删除」被卡片边缘切掉。
    constexpr float kActionBtnW = 54.0f;
    constexpr float kActionBtnStep = 60.0f;  // 54 + 6
    constexpr float kActionPad = 18.0f;      // 与卡片左侧内容的 18px 内边距对称
    constexpr float kActionGroupW = 4.0f * kActionBtnStep + kActionBtnW;  // 294
    const float action_x = layout.x + layout.w - kActionPad - kActionGroupW;
    // 行内按钮统一纯文字：原先「启动/关闭/删除」带图标、「编辑/启停」不带，
    // 并排时疏密不齐；54px 宽里塞 16px 图标反而挤压文字。按钮作用改由悬浮提示承担，
    // 因此每个按钮都挂一条 tooltip（机制见 widgets.h 的 Button::tooltip）。
    //
    // 在途请求（启停交给 program_runner 后台执行）期间：本行两个按钮显示「启动中 / 关闭中」
    // 并禁用 —— 禁用按钮不注册命中（见 pages.h::draw_command_button），天然防重复提交，
    // 也不会出现「点了没反应」的误解。3 字文案在 54px 宽内放得下（正文 13px）。
    bool pending = false;
    bool pending_start = false;
    for (const auto& op : st.programs_page.pending_ops) {
      if (op.program_id != profile.id) continue;
      pending = true;
      pending_start = op.is_start;
      break;
    }
    Button start{pending_start ? "启动中" : "启动", nullptr, BtnStyle::Standard,
                 profile.enabled && !pending,
                 RectF(action_x, y + 40, kActionBtnW, 26),
                 "按配置的参数与提权设置启动该软件"};
    draw_canvas_command_button(fc, start, program_row_cmd(row, kProgramRowSlotStart));
    Button stop{(pending && !pending_start) ? "关闭中" : "关闭", nullptr, BtnStyle::Danger,
                profile.enabled && !pending,
                RectF(action_x + kActionBtnStep, y + 40, kActionBtnW, 26),
                "优先优雅关闭，超时后按「允许强制关闭」处理"};
    draw_canvas_command_button(fc, stop, program_row_cmd(row, kProgramRowSlotStop));
    Button edit{"编辑", nullptr, BtnStyle::Subtle, true,
                RectF(action_x + 2 * kActionBtnStep, y + 40, kActionBtnW, 26),
                "编辑该软件的名称、路径、参数与关闭规则"};
    draw_canvas_command_button(fc, edit, program_row_cmd(row, kProgramRowSlotSelect));
    Button toggle{"启停", nullptr, BtnStyle::Subtle, true,
                  RectF(action_x + 3 * kActionBtnStep, y + 40, kActionBtnW, 26),
                  "启用或停用该配置；停用后不参与托管与定时规则"};
    draw_canvas_command_button(fc, toggle, program_row_cmd(row, kProgramRowSlotToggle));
    Button remove{"删除", nullptr, BtnStyle::Danger, true,
                  RectF(action_x + 4 * kActionBtnStep, y + 40, kActionBtnW, 26),
                  "删除该配置及其关闭规则（软件运行中不可删除）"};
    draw_canvas_command_button(fc, remove, program_row_cmd(row, kProgramRowSlotDelete));
    y += 84;
  }

  // 3.14.0：原先这里还有一个「关闭规则」区块（为该软件新增 / 删除定时关闭规则）。
  // 它整体并入「计划中心」—— 那里能一次管完两类计划的创建与取消，且支持启动 / 停止、
  // 每天 / 工作日 / 每周与限定次数。本页只留「配置 + 行内启停」。
  // 已有的规则数据不清空：它们照旧存在 config.toml 里，并显示在计划中心的列表中。
  return y;
}

}  // namespace gui
