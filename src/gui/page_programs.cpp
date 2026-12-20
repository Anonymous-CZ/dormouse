#include "gui/pages.h"

#include <mutex>
#include <string>

#include "gui/edit_fields.h"

namespace gui {

void draw_page_programs(FrameContext& fc, UiState& st) {
  const Palette& palette = fc.palette();
  const Layout& layout = fc.layout();
  void* gfx = fc.gfx();
  float y = layout.y;

  draw_text(gfx, "软件控制", layout.x, y, 3, palette.text_primary);
  draw_text(gfx, "管理本机软件路径、启动参数与关闭规则", layout.x, y + 30, 1,
            palette.text_tertiary);
  y += 56;

  Button add_button;
  add_button.text = "新增软件";
  add_button.icon = icons::PLUS;
  add_button.style = BtnStyle::Accent;
  add_button.rect = RectF(layout.x, y, 112, 32);
  add_button.tooltip = "新增一条软件托管配置（路径、参数与关闭规则）";
  draw_command_button(fc, add_button, CMD_PROGRAM_NEW);
   Button flow_button;
   flow_button.text = "软件联动流程";
   flow_button.icon = nullptr;
   flow_button.style = BtnStyle::Standard;
   flow_button.rect = RectF(layout.x + 128, y, 150, 32);
   flow_button.tooltip = "按步骤配置触发条件、动作和延迟，例如雷神加速成功后启动游戏";
   draw_command_button(fc, flow_button, CMD_PROGRAM_FLOW);
   y += 48;

   if (st.programs_page.flow_open) {
     draw_card(gfx, RectF(layout.x, y, layout.w, 430));
     const float flow_x = layout.x + 18;
     draw_text(gfx, "软件联动流程", flow_x, y + 14, 2, palette.text_primary);
     draw_text(gfx, "流程名称", flow_x, y + 48, 1, palette.text_secondary);
     edit_fields::draw_frame(fc, "program_flow_name", RectF(flow_x + 72, y + 42, 220, 30));
     std::string target_name = "未选择";
     {
       std::lock_guard<std::recursive_mutex> lock(st.programs.mutex);
       for (const auto& profile : st.programs.store.profiles) {
         if (profile.id == st.programs_page.flow_target_id) {
           target_name = profile.name;
           break;
         }
       }
     }
     draw_text(gfx, "目标软件：" + target_name, flow_x + 320, y + 48, 1, palette.text_secondary);
     Button target_next{"切换目标", nullptr, BtnStyle::Subtle, true,
                        RectF(flow_x + 500, y + 42, 90, 30),
                        "从已添加的软件中切换流程目标"};
     draw_command_button(fc, target_next, CMD_PROGRAM_FLOW_TARGET_NEXT);
     draw_text(gfx, "触发条件", flow_x, y + 94, 1, palette.text_secondary);
     Button process_trigger{"程序启动", nullptr, st.programs_page.flow_trigger == "process_start" ? BtnStyle::Accent : BtnStyle::Subtle,
                            true, RectF(flow_x + 72, y + 86, 110, 30), "目标程序出现后执行流程"};
     draw_command_button(fc, process_trigger, CMD_PROGRAM_FLOW_TRIGGER_PROCESS);
     Button leigod_trigger{"雷神成功", nullptr, st.programs_page.flow_trigger == "leigod_success" ? BtnStyle::Accent : BtnStyle::Subtle,
                           true, RectF(flow_x + 190, y + 86, 110, 30), "雷神日志确认加速成功后执行流程"};
     draw_command_button(fc, leigod_trigger, CMD_PROGRAM_FLOW_TRIGGER_LEIGOD);
     draw_text(gfx, "动作", flow_x, y + 140, 1, palette.text_secondary);
     const auto flow_toggle = [&](const char* label, bool value, Cmd command, float x) {
       Button button{value ? std::string("已选：") + label : std::string("未选：") + label,
                     nullptr, value ? BtnStyle::Accent : BtnStyle::Subtle, true,
                     RectF(x, y + 132, 180, 30), "点击切换此动作"};
       draw_command_button(fc, button, command);
     };
     flow_toggle("启动游戏", st.programs_page.flow_start_target, CMD_PROGRAM_FLOW_TOGGLE_START, flow_x + 60);
     flow_toggle("调整音量", st.programs_page.flow_apply_volume, CMD_PROGRAM_FLOW_TOGGLE_VOLUME, flow_x + 250);
     flow_toggle("调整亮度", st.programs_page.flow_apply_brightness, CMD_PROGRAM_FLOW_TOGGLE_BRIGHTNESS, flow_x + 440);
     flow_toggle("声音锁", st.programs_page.flow_apply_sound_lock, CMD_PROGRAM_FLOW_TOGGLE_SOUND, flow_x + 60);
     flow_toggle("退出后停雷神", st.programs_page.flow_stop_leigod, CMD_PROGRAM_FLOW_TOGGLE_STOP_LEIGOD, flow_x + 250);
     draw_text(gfx, "参数", flow_x, y + 230, 1, palette.text_secondary);
     draw_text(gfx, "音量（%）", flow_x + 60, y + 236, 1, palette.text_secondary);
     edit_fields::draw_frame(fc, "program_flow_volume", RectF(flow_x + 132, y + 230, 90, 30));
     draw_text(gfx, "亮度（%）", flow_x + 250, y + 236, 1, palette.text_secondary);
     edit_fields::draw_frame(fc, "program_flow_brightness", RectF(flow_x + 322, y + 230, 90, 30));
     draw_text(gfx, "等待（秒）", flow_x + 440, y + 236, 1, palette.text_secondary);
     edit_fields::draw_frame(fc, "program_flow_delay", RectF(flow_x + 512, y + 230, 70, 30));
     draw_text(gfx, "普通程序启动不需要雷神。选择“雷神成功”时，雷神客户端必须保持运行。",
               flow_x, y + 286, 5, palette.text_tertiary);
     draw_text(gfx, "退出后停雷神仅对雷神启动的游戏生效。日志：%APPDATA%\\dormouse\\leigod.log",
               flow_x, y + 312, 5, palette.text_tertiary);
     Button flow_save{"保存流程", icons::CHECK, BtnStyle::Accent, true,
                      RectF(layout.x + layout.w - 112, y + 380, 86, 30),
                      "保存这条流程"};
     draw_command_button(fc, flow_save, CMD_PROGRAM_FLOW_SAVE);
     y += 446;
   }

  if (st.programs_page.form_open) {
    draw_card(gfx, RectF(layout.x, y, layout.w, 520));
    const float form_x = layout.x + 18;
    float form_y = y + 14;
    draw_text(gfx, st.programs_page.editing ? "编辑软件" : "新增软件", form_x, form_y, 2,
              palette.text_primary);
    form_y += 32;
    const auto field = [&](const char* label, const char* name, float width) {
      draw_text(gfx, label, form_x, form_y + 6, 1, palette.text_secondary);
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
    draw_command_button(fc, browse, CMD_PROGRAM_SELECT);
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
      const float label_w = measure_text(label, 0);
      const RectF hit(x, form_y, kSwitchTrackW + kLabelGap + label_w, kRowH);
      fc.register_hit(hit, command, tip);
      Switch sw;
      sw.on = value;
      sw.rect = RectF(x, form_y + (kRowH - kSwitchTrackH) / 2.0f, kSwitchTrackW,
                      kSwitchTrackH);
      draw_switch(gfx, sw, fc.hover_id() == command ? BtnState::Hover : BtnState::Normal);
      draw_text(gfx, label, x + kSwitchTrackW + kLabelGap, form_y, 0,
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
    draw_command_button(fc, save, CMD_PROGRAM_SAVE);
    Button cancel;
    cancel.text = "取消";
    cancel.style = BtnStyle::Subtle;
    cancel.rect = RectF(layout.x + layout.w - 112, y + 478, 86, 30);
    cancel.tooltip = "放弃本次修改，关闭表单";
    draw_command_button(fc, cancel, CMD_PROGRAM_CANCEL);
    if (!st.programs_page.error.empty()) {
      draw_text(gfx, st.programs_page.error, form_x, y + 478, 5, palette.danger);
    }
    y += 536;
  }

  std::lock_guard<std::recursive_mutex> lock(st.programs.mutex);
  if (st.programs.store.profiles.empty()) {
    draw_card(gfx, RectF(layout.x, y, layout.w, 88));
    draw_text(gfx, "还没有软件配置", layout.x + 18, y + 16, 2, palette.text_primary);
    draw_text(gfx, "新增软件后，可在此配置路径、参数和关闭规则", layout.x + 18, y + 48, 1,
              palette.text_tertiary);
    return;
  }

  int row = 0;
  for (const auto& profile : st.programs.store.profiles) {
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
    draw_card(gfx, RectF(layout.x, y, layout.w, 76), 8.0f,
              fc.hover_id() == program_row_cmd(row, kProgramRowSlotSelect));
    fc.register_hit(RectF(layout.x, y, layout.w, 76),
            program_row_cmd(row, kProgramRowSlotSelect));
    draw_text(gfx, ellipsize(profile.name, 0, layout.w - 300), layout.x + 18, y + 12, 0,
              palette.text_primary);
    draw_chip(gfx, RectF(layout.x + 18, y + 40, 58, 22),
              Chip{profile.enabled ? "已启用" : "已停用",
                   profile.enabled ? Tone::Success : Tone::Neutral});
    draw_text(gfx, "运行 " + std::to_string(launch_count) + " · 规则 " +
                  std::to_string(schedule_count),
              layout.x + 92, y + 44, 1, palette.text_secondary);
    draw_text(gfx, "配置版本 " + std::to_string(profile.config_revision),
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
    draw_command_button(fc, start, program_row_cmd(row, kProgramRowSlotStart));
    Button stop{(pending && !pending_start) ? "关闭中" : "关闭", nullptr, BtnStyle::Danger,
                profile.enabled && !pending,
                RectF(action_x + kActionBtnStep, y + 40, kActionBtnW, 26),
                "优先优雅关闭，超时后按「允许强制关闭」处理"};
    draw_command_button(fc, stop, program_row_cmd(row, kProgramRowSlotStop));
    Button edit{"编辑", nullptr, BtnStyle::Subtle, true,
                RectF(action_x + 2 * kActionBtnStep, y + 40, kActionBtnW, 26),
                "编辑该软件的名称、路径、参数与关闭规则"};
    draw_command_button(fc, edit, program_row_cmd(row, kProgramRowSlotSelect));
    Button toggle{"启停", nullptr, BtnStyle::Subtle, true,
                  RectF(action_x + 3 * kActionBtnStep, y + 40, kActionBtnW, 26),
                  "启用或停用该配置；停用后不参与托管与定时规则"};
    draw_command_button(fc, toggle, program_row_cmd(row, kProgramRowSlotToggle));
    Button remove{"删除", nullptr, BtnStyle::Danger, true,
                  RectF(action_x + 4 * kActionBtnStep, y + 40, kActionBtnW, 26),
                  "删除该配置及其关闭规则（软件运行中不可删除）"};
    draw_command_button(fc, remove, program_row_cmd(row, kProgramRowSlotDelete));
    ++row;
    y += 84;
  }

  // 3.14.0：原先这里还有一个「关闭规则」区块（为该软件新增 / 删除定时关闭规则）。
  // 它整体并入「计划中心」—— 那里能一次管完两类计划的创建与取消，且支持启动 / 停止、
  // 每天 / 工作日 / 每周与限定次数。本页只留「配置 + 行内启停」。
  // 已有的规则数据不清空：它们照旧存在 config.toml 里，并显示在计划中心的列表中。
}

}  // namespace gui
