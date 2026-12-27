// 设置页：常规开关 → 主题 → 音量与亮度快捷键 → 临时禁用鼠标与键盘 → 设备与账号 →
//         已授权软件 → 云端轮询 → 关于。
//
// 与其它页面不同：本页内容可能超出可视区，需要滚动。
// 约定：传入的 page_layout 必须是「已减去滚动偏移」的布局副本，
// 本函数只读它、不改写；返回值是内容底部（同一滚动坐标系），
// 供 on_paint 用 scroll_math::max_scroll() 计算滚动范围。
#include "gui/pages.h"

#include <algorithm>
#include <string>
#include <vector>

#include "gui/cloud_link.h"
#include "gui/edit_fields.h"
#include "gui/hotkey_host.h"
#include "gui/input_lock.h"
#include "gui/input_lock_math.h"
#include "gui/program_host.h"
#include "updater.h"
#include "version.h"
#include "version.h"
// 版本历史表：CMake 在配置期从 src/version.h 的注释生成（见 CMakeLists 的解析规则），
// 单一真源仍是 version.h —— 页面里不要再手抄一份。
#include "version_history.h"

namespace gui {

namespace {

// 把「结尾的（补充说明）」从正文里拆出来：正文照常排、到边自己换行（所有行同一字号），
// 括号里的补充单独起一行并小一号。
//
// 为什么只认**结尾**那一对括号：句中括号（"…计划持久化到 plans.json（保留 7 天）、列表加…"）
// 是正文的一部分，拆出来会把一句话拦腰截断，读起来更糊涂。找不到配对时原样返回，绝不丢字。
void split_trailing_note(const std::string& text, std::string& body, std::string& note) {
  const std::string kOpen = "（";
  const std::string kClose = "）";
  body = text;
  note.clear();
  if (text.size() <= kOpen.size() + kClose.size()) return;
  if (text.compare(text.size() - kClose.size(), kClose.size(), kClose) != 0) return;
  const std::size_t open = text.rfind(kOpen);
  if (open == std::string::npos || open == 0) return;
  std::string inner = text.substr(open + kOpen.size(),
                                 text.size() - open - kOpen.size() - kClose.size());
  while (!inner.empty() && (inner.back() == ' ' || inner.back() == '\r')) inner.pop_back();
  if (inner.empty()) return;  // 空括号：当作正文原样显示
  body = text.substr(0, open);
  note = inner;
}

}  // namespace

float draw_page_settings(FrameContext& fc, const Layout& page_layout) {
  const Palette& p = fc.palette();
  const UiState& st = fc.state();
  const float l_x = page_layout.x;
  const float l_w = page_layout.w;
  render::Canvas* canvas = fc.canvas();
  float y = page_layout.y;

  render::draw_text(*canvas, "设置", l_x, y, 3, p.text_primary);
  render::draw_text(*canvas, "应用行为、远程接口与关于", l_x, y + 30, 1, p.text_tertiary);
  y += 56;

  // 常规
  render::draw_text(*canvas, "常规", l_x, y, 2, p.text_primary);
  y += 28;
  struct ToggleRow {
    const char* label;
    const char* desc;
    bool on;
    Cmd cmd;
  };
  const ToggleRow rows[] = {
      {"开机自启", "登录 Windows 后自动驻留托盘", st.settings.autostart, CMD_SET_AUTOSTART},
      {"关闭窗口时最小化到托盘", "关闭按钮不退出程序", st.settings.minimize_to_tray,
       CMD_SET_TRAY_MIN},
      {"执行前提醒", "计划触发前弹提醒（系统通知 + 置顶浮层）", st.settings.remind, CMD_SET_REMIND},
      {"性能监控页", "开启后在侧栏显示「性能监控」页并采集系统性能数据（默认关闭）",
       st.metrics.metrics_enabled, CMD_SET_METRICS_PAGE},
      {"动画效果", "页面切换时显示淡入和移动动画", st.settings.animations, CMD_SET_ANIMATIONS},
  };
  for (const auto& row : rows) {
    RectF r(l_x, y, l_w, 44);
    render::draw_card(*canvas, r);
    render::draw_text(*canvas, row.label, l_x + 16, y + 6, 0, p.text_primary);
    render::draw_text(*canvas, row.desc, l_x + 16, y + 24, 5, p.text_tertiary);
    // 开关画法统一走 widgets 的 draw_switch（原先内联画在这里，软件控制页表单要复用同一套）。
    // 几何与颜色逐参数不变（40×20 轨道 / 16×16 圆点 / 内缩 2px），只是多了悬停提亮。
    // 整行都是命中区，因此 hover 反馈按「行是否被悬停」给。
    fc.register_hit(r, row.cmd);
    Switch sw;
    sw.on = row.on;
    sw.rect = RectF(l_x + l_w - 56, y + 12, kSwitchTrackW, kSwitchTrackH);
    const BtnState switch_state = fc.hover_id() == row.cmd
                                      ? (fc.pressed_id() == row.cmd ? BtnState::Press : BtnState::Hover)
                                      : BtnState::Normal;
    render::draw_switch(*canvas, sw, switch_state);
    y += 52;
  }

  // 执行前提醒的提前量：上面那行开关只决定「提不提醒」，提前多久原先只能手改 config.toml。
  // 3.9.2 起开关真正接线，这里补上可编辑的秒数（沿用「云端轮询」那一行的几何与范式）。
  {
    render::draw_card(*canvas, RectF(l_x, y, l_w, 52));
    render::draw_text(*canvas, "执行前提醒提前量（秒，0 = 关闭）", l_x + 16, y + 16, 5, p.text_tertiary);
    RectF lead_input(l_x + l_w - 156, y + 12, 64, 28);
    edit_fields::draw_frame(fc, "remind_lead", lead_input);
    Button apply_lead;
    apply_lead.text = "应用";
    apply_lead.style = BtnStyle::Standard;
    apply_lead.rect = RectF(l_x + l_w - 84, y + 12, 68, 28);
    draw_canvas_command_button(fc, apply_lead, CMD_SET_REMIND_LEAD);
    y += 60;
  }
  y += 12;

  // 主题
  render::draw_text(*canvas, "主题", l_x, y, 2, p.text_primary);
  y += 28;
  Segmented theme;
  theme.items = {"亮", "暗", "跟随系统"};
  theme.selected = static_cast<int>(st.settings.theme);
  // 悬停格（三格各是一个命令，widgets 里拿不到 BtnState，由页面换算下标）。
  const Cmd theme_hover = fc.hover_id();
  theme.hover = theme_hover == CMD_SET_THEME_LIGHT   ? 0
                : theme_hover == CMD_SET_THEME_DARK  ? 1
                : theme_hover == CMD_SET_THEME_SYS   ? 2
                                                     : -1;
  theme.rect = RectF(l_x, y, 270, 32);
  fc.register_hit(RectF(l_x, y, 90, 32), CMD_SET_THEME_LIGHT);
  fc.register_hit(RectF(l_x + 90, y, 90, 32), CMD_SET_THEME_DARK);
  fc.register_hit(RectF(l_x + 180, y, 90, 32), CMD_SET_THEME_SYS);
  render::draw_segmented(*canvas, theme);
  y += 48;

  // 渲染后端。页面后端只在下一帧生效，D2D 初始化失败仍由 FrameContext 回退到 GDI+。
  render::draw_text(*canvas, "渲染后端", l_x, y, 2, p.text_primary);
  y += 28;
  render::draw_card(*canvas, RectF(l_x, y, l_w, 58));
  render::draw_text(*canvas, "界面绘制", l_x + 16, y + 10, 0, p.text_primary);
  const std::string backend_note = st.settings.render_backend == "gdi"
                                       ? "GDI+ · 兼容路径，通常占用较少显存"
                                       : "Direct2D / DirectWrite · 默认路径，失败时回退 GDI+";
  render::draw_text(*canvas, backend_note, l_x + 16, y + 32, 5, p.text_tertiary);
  Segmented backend;
  backend.items = {"D2D / DWrite", "GDI+"};
  backend.selected = st.settings.render_backend == "gdi" ? 1 : 0;
  backend.hover = fc.hover_id() == CMD_SET_RENDER_BACKEND_D2D ? 0
                  : fc.hover_id() == CMD_SET_RENDER_BACKEND_GDI ? 1 : -1;
  backend.rect = RectF(l_x + l_w - 232, y + 13, 216, 32);
  fc.register_hit(RectF(l_x + l_w - 232, y + 13, 108, 32), CMD_SET_RENDER_BACKEND_D2D);
  fc.register_hit(RectF(l_x + l_w - 124, y + 13, 108, 32), CMD_SET_RENDER_BACKEND_GDI);
  render::draw_segmented(*canvas, backend);
  y += 72;

  // ── 音量与亮度快捷键（3.16.0）──
  // 整组**默认关闭**（hotkey_math::kDefaultEnabled）。关闭时 hotkey_host 一个钩子都不装，
  // 开销真的是0 —— 这一点必须让用户看见，所以下方常驻一行代价说明（照声音锁「峰值灵敏度」
  // 的代价提示范式：常驻、恒占位、不跳版，用户要在**点之前**就看到）。
  render::draw_text(*canvas, "音量与亮度快捷键", l_x, y, 2, p.text_primary);
  y += 28;
  {
    RectF sw_row(l_x, y, l_w, 44);
    render::draw_card(*canvas, sw_row);
    render::draw_text(*canvas, "启用全局快捷键", l_x + 16, y + 6, 0, p.text_primary);
    render::draw_text(*canvas, "开启后可在任意软件上直接调节音量与屏幕亮度", l_x + 16, y + 24, 5,
              p.text_tertiary);
    fc.register_hit(sw_row, kHotkeyToggleCmd);
    Switch sw;
    sw.on = st.settings.hotkey_enabled;
    sw.rect = RectF(l_x + l_w - 56, y + 12, kSwitchTrackW, kSwitchTrackH);
    const BtnState switch_state = fc.hover_id() == kHotkeyToggleCmd
                                      ? (fc.pressed_id() == kHotkeyToggleCmd ? BtnState::Press
                                                                             : BtnState::Hover)
                                      : BtnState::Normal;
    render::draw_switch(*canvas, sw, switch_state);
    y += 52;
  }
  {
    // 代价说明 + 挂载状态。常驻两行，不随开关跳版（跳版会让「刚点开关，整块往下移」）。
    const bool hk_on = st.settings.hotkey_enabled;
    const char* cost = hk_on
                           ? "已开启：后台需监听全局滚轮/按键事件，CPU 占用极小（无输入时几乎为零）"
                           : "默认关闭。开启后需在后台监听全局滚轮（及按键）事件，CPU 占用极小；"
                             "关闭时不安装任何钩子，完全无开销";
    render::draw_text(*canvas, render::ellipsize(*canvas, cost, 5, l_w - 32), l_x + 16, y, 5,
              hk_on ? p.caution : p.text_tertiary);
    y += 20;
    // 挂载状态必须能看见：否则「开关显示开着、按了没反应」用户只会以为软件坏了。
    std::string hk_status;
    Color hk_color = p.text_tertiary;
    if (!hotkey_host::running()) {
      hk_status = "当前运行方式不支持全局快捷键";
      hk_color = p.danger;
    } else if (!hk_on) {
      hk_status = "未启用 · 未安装任何钩子";
    } else if (hotkey_host::keyboard_hook_installed()) {
      hk_status = "已挂载 · 滚轮与键盘钩子均在监听";
      hk_color = p.accent;
    } else if (hotkey_host::mouse_hook_installed()) {
      hk_status = "已挂载 · 仅滚轮钩子在监听（没有绑定键盘触发）";
      hk_color = p.accent;
    } else {
      const std::string why = hotkey_host::last_error();
      hk_status = "挂载失败：" + (why.empty() ? std::string("未知原因") : why);
      hk_color = p.danger;
    }
    render::draw_text(*canvas, render::ellipsize(*canvas, hk_status, 5, l_w - 32), l_x + 16, y, 5, hk_color);
    y += 26;
  }
  // 四个动作行。三个触发器按钮**本身就是录制入口**（点一下 = 绑成这个触发器并开始录，
  // 再点同一个取消），因此不另设「触发方式选择器 + 录制」—— 那会让一行塞不下四件东西，
  // 窄窗口（最小 760）下必然挤成两行。按钮从右往左排，压缩时先压中间的绑定文案。
  // 只渲染前四个（音量 / 亮度）动作：截图那四个在「截图」页的独立热键卡里。
  // 行命令的编号仍是动作下标，因此录制状态机（hotkey_recording）两个页面共用。
  for (int row = 0; row < hotkey_math::kVolumeActionCount; ++row) {
    const bool recording = st.settings.hotkey_recording == row;
    const RectF card(l_x, y, l_w, 44);
    // 录制中的那一行整卡提亮（复用 draw_card 的 hover 层当「正在录」态）并加描边。
    render::draw_card(*canvas, card, 8.0f, recording);
    if (recording) render::draw_rounded_stroke(*canvas, card, p.accent, 8.0f, 1.0f);

    const float pad = 16.0f;
    const float btn_w = 56.0f;
    const float gap = 6.0f;
    const float btn_y = y + 8.0f;
    const float clear_x = l_x + l_w - pad - btn_w;
    const float key_x = clear_x - gap - btn_w;
    const float down_x = key_x - gap - btn_w;
    const float up_x = down_x - gap - btn_w;

    render::draw_text(*canvas, hotkey_math::action_label(static_cast<hotkey_math::Action>(row)), l_x + pad, y,
              0, recording ? p.accent : p.text_primary, true, 44.0f);

    // 绑定文案 / 录制提示。录制时显示「已按住：Alt，松开即完成」—— 用户必须能实时看到
    // 自己按没按上，否则会一直按住不松手（然后以为程序卡住）。
    const float text_x = l_x + pad + 64.0f;
    const float text_w = std::max(up_x - gap - text_x, 0.0f);
    if (text_w > 24.0f) {
      std::string detail;
      Color detail_color = p.text_secondary;
      if (recording) {
        const uint8_t mods = st.settings.hotkey_recording_mods;
        detail = mods != 0 ? ("已按住：" + hotkey_math::mods_label(mods) + "，松开即完成")
                           : std::string(hotkey_math::recording_hint(
                                 st.settings.hotkey_recording_trigger));
        detail_color = p.accent;
      } else {
        detail = hotkey_math::binding_label(st.settings.hotkey_bindings[row]);
        // 未设置是合法的中间状态（用户主动清掉的），用弱化色而不是报错色。
        if (!st.settings.hotkey_bindings[row].is_set()) detail_color = p.text_disabled;
      }
      render::draw_text(*canvas, render::ellipsize(*canvas, detail, 5, text_w), text_x, y, 5, detail_color, true, 44.0f);
    }

    struct TriggerBtn {
      int slot;
      float x;
      hotkey_math::Trigger trigger;
      const char* text;
      const char* tip;
    };
    const TriggerBtn trigger_btns[] = {
        {kHotkeySlotTriggerUp, up_x, hotkey_math::Trigger::WheelUp, "滚轮上",
         "点一下：把该动作绑成「滚轮上」并开始录制"},
        {kHotkeySlotTriggerDown, down_x, hotkey_math::Trigger::WheelDown, "滚轮下",
         "点一下：把该动作绑成「滚轮下」并开始录制"},
        {kHotkeySlotTriggerKey, key_x, hotkey_math::Trigger::Key, "键盘",
         "点一下：改用键盘组合键触发，直接按下组合键即完成"},
    };
    for (const auto& tb : trigger_btns) {
      const bool active = recording ? (st.settings.hotkey_recording_trigger == tb.trigger)
                                    : (st.settings.hotkey_bindings[row].trigger == tb.trigger);
      Button btn;
      btn.text = tb.text;
      btn.style = active ? BtnStyle::Accent : BtnStyle::Standard;
      btn.tooltip = tb.tip;
      btn.rect = RectF(tb.x, btn_y, btn_w, 28.0f);
      draw_canvas_command_button(fc, btn, hotkey_row_cmd(row, tb.slot));
    }
    Button clear_btn;
    clear_btn.text = "清除";
    clear_btn.style = BtnStyle::Subtle;
    clear_btn.tooltip = "取消该动作的快捷键";
    clear_btn.rect = RectF(clear_x, btn_y, btn_w, 28.0f);
    draw_canvas_command_button(fc, clear_btn, hotkey_row_cmd(row, kHotkeySlotClear));
    y += 52;
  }
  // 步进档位 + 恢复默认（同一行：左边标签 + 四格分段，右边一个按钮）。
  // 「恢复默认」只复位 4 条绑定与步进，**不动总开关** —— 把用户明确打开的开关一起关掉
  // 会让人以为功能坏了。
  {
    render::draw_card(*canvas, RectF(l_x, y, l_w, 44));
    render::draw_text(*canvas, "每格步进", l_x + 16, y, 0, p.text_primary, true, 44.0f);
    Button reset_btn;
    reset_btn.text = "恢复默认";
    reset_btn.style = BtnStyle::Standard;
    reset_btn.tooltip = "四个动作与步进回到出厂值（音量上/下 = Alt + 滚轮上/下，亮度未设置）";
    reset_btn.rect = RectF(l_x + l_w - 16 - 88, y + 8, 88, 28);
    draw_canvas_command_button(fc, reset_btn, kHotkeyResetCmd);

    const float seg_x = l_x + 16 + 64;
    // 四格均分剩余宽度，下限 4×48：比这更窄就压掉标签区，而不是让格子小到点不准。
    const float seg_w = std::max(reset_btn.rect.x - 8.0f - seg_x, 48.0f * 4);
    const float cell = seg_w / static_cast<float>(hotkey_math::kStepOptionCount);
    const int selected = hotkey_math::step_index_of(st.settings.hotkey_step_percent);
    const int hk_hover = static_cast<int>(fc.hover_id());
    Segmented step_seg;
    for (int i = 0; i < hotkey_math::kStepOptionCount; ++i) {
      step_seg.items.push_back(std::to_string(hotkey_math::step_option_at(i)) + "%");
    }
    // 脏配置已被归一，这里只是双保险：绝不留「一格都没选中」那种看起来像没生效的状态。
    step_seg.selected =
        selected >= 0 ? selected : hotkey_math::step_index_of(hotkey_math::kDefaultStepPercent);
    step_seg.hover = is_hotkey_step_cmd(hk_hover) ? hotkey_step_index_of(hk_hover) : -1;
    step_seg.rect = RectF(seg_x, y + 8, seg_w, 28);
    for (int i = 0; i < hotkey_math::kStepOptionCount; ++i) {
      fc.register_hit(RectF(seg_x + cell * static_cast<float>(i), y + 8, cell, 28),
                      hotkey_step_cmd(i));
    }
    render::draw_segmented(*canvas, step_seg);
    y += 52;
  }
  y += 12;

  // ── 临时禁用鼠标与键盘（3.21.0）──
  // 用途：远程控制期间挡掉被控端的现场物理输入。三条必须让用户**点之前**就看见的信息：
  //   ① 紧急解除组合（本机被锁住后唯一不依赖鼠标键盘的退路）；
  //   ② 自动解除时机（休眠/睡眠/锁屏/注销/关机）；
  //   ③ 能力边界（非提权时拦不住高权限窗口的输入）—— 不写清就会被当成「功能坏了」。
  render::draw_text(*canvas, "临时禁用鼠标与键盘", l_x, y, 2, p.text_primary);
  y += 28;
  {
    struct LockRow {
      const char* label;
      const char* desc;
      bool on;
      int slot;
    };
    const LockRow lock_rows[] = {
        {"禁用鼠标", "本机鼠标 / 触摸板输入不再生效（远程注入的输入不受影响）",
         st.input_lock.mouse, kInputLockSlotMouse},
        {"禁用键盘", "本机键盘输入不再生效（远程注入的输入不受影响）", st.input_lock.keyboard,
         kInputLockSlotKeyboard},
    };
    for (const auto& row : lock_rows) {
      RectF r(l_x, y, l_w, 44);
      render::draw_card(*canvas, r);
      render::draw_text(*canvas, row.label, l_x + 16, y + 6, 0, p.text_primary);
      render::draw_text(*canvas, render::ellipsize(*canvas, row.desc, 5, l_w - 100), l_x + 16, y + 24, 5, p.text_tertiary);
      const Cmd cmd = input_lock_cmd(row.slot);
      fc.register_hit(r, cmd);
      Switch sw;
      sw.on = row.on;
      sw.rect = RectF(l_x + l_w - 56, y + 12, kSwitchTrackW, kSwitchTrackH);
      const BtnState switch_state = fc.hover_id() == cmd
                                        ? (fc.pressed_id() == cmd ? BtnState::Press : BtnState::Hover)
                                        : BtnState::Normal;
      render::draw_switch(*canvas, sw, switch_state);
      y += 52;
    }
  }
  {
    // 时长输入行：与「云端轮询 / 执行前提醒提前量」同一套几何与范式。
    render::draw_card(*canvas, RectF(l_x, y, l_w, 56));
    render::draw_text(*canvas, "禁用时长（分钟，1~120）", l_x + 16, y + 20, 5, p.text_tertiary);
    RectF lock_min_input(l_x + l_w - 156, y + 14, 64, 28);
    edit_fields::draw_frame(fc, "input_lock_min", lock_min_input);
    Button apply_lock_min;
    apply_lock_min.text = "应用";
    apply_lock_min.style = BtnStyle::Standard;
    apply_lock_min.tooltip = "禁用中修改时长 = 以新时长重新计时（远程「延长」的语义与此一致）";
    apply_lock_min.rect = RectF(l_x + l_w - 84, y + 14, 68, 28);
    draw_canvas_command_button(fc, apply_lock_min, input_lock_cmd(kInputLockSlotApply));
    y += 64;
  }
  {
    // 状态行：填的是**生效值**（input_lock 的原子量回读），不是 UiState 的镜像 ——
    // 与全局热键的「已挂载 / 挂载失败」同一口径，装钩失败必须在这里如实画出来。
    const input_lock::State live = input_lock::state();
    input_lock_math::StatusInputs si;
    si.mouse = live.mouse;
    si.keyboard = live.keyboard;
    si.remain_ms = live.remain_ms;
    si.host_running = input_lock::running();
    si.mouse_installed = input_lock::mouse_hook_installed();
    si.keyboard_installed = input_lock::keyboard_hook_installed();
    // 只在真出问题时才去取失败原因：last_error() 要拿一把锁，而绘制帧里除了这几条
    // 无锁原子读之外不该有多余动作（与声音锁表头「不上锁、不阻塞」同一约束）。
    const bool hook_broken = (si.mouse && !si.mouse_installed) ||
                             (si.keyboard && !si.keyboard_installed);
    if (!si.host_running || hook_broken) si.error = input_lock::last_error();
    si.pending = st.input_lock.pending;
    si.pending_mouse = st.input_lock.pending_mouse;
    si.pending_keyboard = st.input_lock.pending_keyboard;
    si.pending_seconds =
        input_lock_math::countdown_seconds(st.input_lock.pending_deadline_ms - now_ms());
    // 取消提示只在展示窗口内有效（tick 负责到期清位，这里再判一次时间是为了不依赖那一拍）。
    si.cancelled_hint = st.input_lock.cancelled_at_ms > 0 &&
                        now_ms() - st.input_lock.cancelled_at_ms <
                            input_lock_math::kCancelledHintMs;

    const bool broken = (!si.host_running) || hook_broken;
    const bool locked = input_lock_math::any_locked(si.mouse, si.keyboard);
    const Color status_color = broken ? p.danger : (locked ? p.accent : p.text_tertiary);
    render::draw_text(*canvas, render::ellipsize(*canvas, input_lock_math::status_text(si), 5, l_w - 32), l_x + 16, y, 5,
              status_color);
    y += 20;
    // 边界说明必须**完整**读到（尤其「非管理员拦不住高权限窗口」与三条自动解除时机）：
    // 单行 ellipsize 会把它截成半句，而这句话正是「功能看起来没生效」时的唯一解释。
    // 折两行；行数固定（文案是常量），因此卡片高度不会随状态跳版。
    for (const auto& line : render::wrap_text(*canvas, input_lock_math::kBoundaryNote, 5, l_w - 32, 2)) {
      render::draw_text(*canvas, line, l_x + 16, y, 5, p.text_tertiary);
      y += 17;
    }
    y += 9;

    // 操作行：反悔窗口里给「取消」，锁定时给「立即解除」；两者都不成立时这一行只说明
    // 紧急组合（常驻，用户点之前就能看到）。
    render::draw_card(*canvas, RectF(l_x, y, l_w, 44));
    const char* hint = si.pending
                           ? "倒计时结束后才真正禁用，点右侧「取消」可撤回"
                           : (locked ? "需要提前解除：本机点右侧按钮，或按紧急组合"
                                     : "两个开关都关着时不安装任何钩子，CPU 开销为 0");
    Button action_btn;
    action_btn.style = BtnStyle::Standard;
    if (si.pending) {
      action_btn.text = "取消";
      action_btn.tooltip = "撤回这次禁用（不会解除已经在生效的那部分）";
    } else if (locked) {
      action_btn.text = "立即解除";
      action_btn.style = BtnStyle::Accent;
      action_btn.tooltip = "立即恢复本机鼠标与键盘输入";
    }
    const bool show_btn = si.pending || locked;
    const float hint_w = show_btn ? (l_w - 32 - 104) : (l_w - 32);
    render::draw_text(*canvas, render::ellipsize(*canvas, hint, 5, hint_w), l_x + 16, y, 5, p.text_secondary, true, 44.0f);
    if (show_btn) {
      action_btn.rect = RectF(l_x + l_w - 16 - 88, y + 8, 88, 28);
      draw_canvas_command_button(fc, action_btn,
                          input_lock_cmd(si.pending ? kInputLockSlotCancel
                                                    : kInputLockSlotRelease));
    }
    y += 52;
  }
  y += 12;

  // 设备与账号组
  render::draw_text(*canvas, "设备与账号", l_x, y, 2, p.text_primary);
  y += 28;
  render::draw_card(*canvas, RectF(l_x, y, l_w, 110));
  draw_remote_controls(fc, l_x + 16, y + 12);
  y += 118;

  // 远程能力组（3.27 起）：按组开关，切换后立刻唤醒轮询上报。
  // 组必须与 kAllCaps 一一对应 —— 漏一组等于该能力永远无法从本机授权；危险组
  // （性能 / 键鼠锁定）开启前由 commands.cpp 弹确认。
  //
  // 开关点了必须有可见结果：未配对时开关无处上报（点了只会弹回原状），所以先把
  // 「远程状态」写在这个区块里 —— 首页才显示 status_text()，设置页此前看不到任何反馈。
  struct CapRow {
    Cmd cmd = CMD_SET_REMOTE_CAP_0;
    const char* title = "";
    const char* desc = "";
    cloud_link::CapGroup group = cloud_link::CapGroup::Display;
    bool danger = false;
  };
  if (DORMOUSE_SUPABASE_URL[0] && DORMOUSE_SUPABASE_KEY[0]) {
    render::draw_text(*canvas, "远程能力", l_x, y, 2, p.text_primary);
    y += 28;
    const bool paired = cloud_link::paired();
    render::draw_text(*canvas,
              render::ellipsize(*canvas, paired ? cloud_link::status_text()
                               : std::string("未配对：开关暂时不可用，请先在首页「从剪贴板配对」"),
                        5, l_w - 32),
              l_x, y, 5, paired ? p.text_secondary : p.caution);
    y += 24;
    const CapRow cap_rows[] = {
        {CMD_SET_REMOTE_CAP_0, "远程显示", "息屏 / 点亮 / 亮度读写 / 电源诊断",
         cloud_link::CapGroup::Display, false},
        {CMD_SET_REMOTE_CAP_1, "远程电源与计划", "休眠 / 睡眠 / 唤醒 / 计划 / 状态刷新",
         cloud_link::CapGroup::Power, false},
        {CMD_SET_REMOTE_CAP_2, "远程软件控制", "启动 / 停止 / 计划与配置",
         cloud_link::CapGroup::Programs, false},
        {CMD_SET_REMOTE_CAP_3, "远程性能操作", "高温守卫 / 按名字结束进程（危险）",
         cloud_link::CapGroup::Performance, true},
        {CMD_SET_REMOTE_CAP_4, "远程键鼠锁定", "临时锁定鼠标或键盘（危险，紧急组合仍可解锁）",
         cloud_link::CapGroup::InputLock, true},
    };
    float card_h = 16.0f;
    for (const CapRow& row : cap_rows) card_h += 52.0f + (row.danger ? 20.0f : 0.0f);
    render::draw_card(*canvas, RectF(l_x, y, l_w, card_h));
    float ry = y + 8.0f;
    for (const CapRow& row : cap_rows) {
      const bool on = cloud_link::capability_group_enabled(row.group);
      RectF hit(l_x + 8, ry, l_w - 16, 44);
      render::draw_text(*canvas, row.title, l_x + 24, ry + 6, 0, p.text_primary);
      render::draw_text(*canvas, render::ellipsize(*canvas, row.desc, 5, l_w - 120), l_x + 24, ry + 24, 5,
                row.danger ? (on ? p.caution : p.text_tertiary) : p.text_tertiary);
      fc.register_hit(hit, row.cmd);
      Switch sw;
      sw.on = on;
      sw.rect = RectF(l_x + l_w - 56, ry + 12, kSwitchTrackW, kSwitchTrackH);
      const BtnState switch_state = fc.hover_id() == row.cmd
                                        ? (fc.pressed_id() == row.cmd ? BtnState::Press : BtnState::Hover)
                                        : BtnState::Normal;
      render::draw_switch(*canvas, sw, switch_state);
      ry += 52;
      if (row.danger) {
        render::draw_text(*canvas, on ? "已开启：网页可远程结束进程 / 锁定键鼠，随时可在此关闭"
                         : "默认关闭。开启后网页才能远程结束进程 / 锁定键鼠",
                  l_x + 24, ry, 5, p.text_tertiary);
        ry += 20;
      }
    }
    y += card_h + 12;

    // ── 上报间隔 + 线程资源占用（3.32.0）──
    // 间隔行的几何与「云端轮询 / 拉取间隔」完全同款（64 宽输入框 + 68 应用按钮），
    // 占用行常驻不跳版：用户要在点开关**之前**就看到这条链路要花多少 CPU / 内存。
    render::draw_card(*canvas, RectF(l_x, y, l_w, 96));
    render::draw_text(*canvas, "上报间隔（秒，最低 5）", l_x + 16, y + 12, 5, p.text_tertiary);
    RectF push_input(l_x + l_w - 156, y + 8, 64, 28);
    edit_fields::draw_frame(fc, "push_interval", push_input);
    Button apply_push;
    apply_push.text = "应用";
    apply_push.style = BtnStyle::Standard;
    apply_push.tooltip = "向云端同步能力状态的最短间隔；实际同步随拉取节奏与开关切换即时发生";
    apply_push.rect = RectF(l_x + l_w - 84, y + 8, 68, 28);
    draw_canvas_command_button(fc, apply_push, CMD_SET_PUSH_INTERVAL);
    // 占用行与远程能力开关实时同步：未配对 / 能力全关时云端线程不做任何网络调用，
    // remote_active() 为假 —— 此时显示「远程未启用」，不拿 0 冒充「空闲但仍在轮询」。
    const cloud_link::ThreadUsage usage = cloud_link::thread_usage();
    std::string usage_text;
    Color usage_color = p.text_tertiary;
    if (!cloud_link::remote_active()) {
      usage_text = "远程未启用 · 线程无网络任务，CPU 占用为 0";
      usage_color = p.text_disabled;
    } else {
      char buf[96];
      std::snprintf(buf, sizeof(buf), "线程占用 · CPU 累计 %.1f 秒 · 进程内存 %.1f MB",
                    usage.cpu_sec, usage.mem_mb);
      usage_text = buf;
    }
    render::draw_text(*canvas, render::ellipsize(*canvas, usage_text, 5, l_w - 32), l_x + 16, y + 48, 5, usage_color);
    render::draw_text(*canvas, render::ellipsize(*canvas, "CPU 为该线程累计时间；内存取进程工作集（线程与 UI 共享地址空间）",
                             5, l_w - 32),
              l_x + 16, y + 68, 5, p.text_disabled);
    y += 108;
  }

  render::draw_text(*canvas, "已授权软件", l_x, y, 2, p.text_primary);
  y += 28;
  render::draw_card(*canvas, RectF(l_x, y, l_w, 62));
  render::draw_text(*canvas, std::to_string(program_host::profile_count(st)) + " 个本地软件配置",
            l_x + 16, y + 10, 0, p.text_primary);
  render::draw_text(*canvas, "路径、参数和关闭规则仅保存在本机；修改后重启客户端生效",
            l_x + 16, y + 32, 5, p.text_tertiary);
  Button open_program_config;
  open_program_config.text = "打开配置";
  open_program_config.style = BtnStyle::Standard;
  open_program_config.rect = RectF(l_x + l_w - 104, y + 16, 88, 30);
  draw_canvas_command_button(fc, open_program_config, CMD_SET_OPEN_PROGRAM_CONFIG);
  y += 76;

  // 云端轮询
  render::draw_text(*canvas, "云端轮询", l_x, y, 2, p.text_primary);
  y += 28;
  render::draw_card(*canvas, RectF(l_x, y, l_w, 56));
  render::draw_text(*canvas, "拉取间隔（秒，最低 10）", l_x + 16, y + 20, 5, p.text_tertiary);
  RectF poll_input(l_x + l_w - 156, y + 14, 64, 28);
  edit_fields::draw_frame(fc, "poll_interval", poll_input);
  Button apply_poll;
  apply_poll.text = "应用";
  apply_poll.style = BtnStyle::Standard;
  apply_poll.rect = RectF(l_x + l_w - 84, y + 14, 68, 28);
  draw_canvas_command_button(fc, apply_poll, CMD_SET_POLL_INTERVAL);
  y += 64;

  // 关于
  render::draw_text(*canvas, "关于", l_x, y, 2, p.text_primary);
  y += 28;

  // ── 版本历史（3.14.2）：卡片高度取决于本块的折行结果，因此**先算布局再画卡片** ──
  // 内容来自 CMake 生成表（顺序已倒排：第 0 条 = 最新版本）。默认只显示第 0 条 ——
  // 用户想知道「这次更新改了什么」，展开才需要看全部。
  // 排版：每条 = 版本号（左列）+ 正文（按列宽自然折行，**所有行同一字号**）+
  //       结尾括号里的补充说明（单独起一行、小一号、缩进一档）。
  // 原先续行用比首行小一号的字号，读起来像同一句话被截断，且断点落在标点前——已改掉。
  constexpr float kHistVerW = 62.0f;   // 左侧版本号列宽（"v3.14.0" 按 11 号字量约 46）
  constexpr int kHistBodyFont = 1;     // 正文：次级 12
  constexpr int kHistNoteFont = 5;     // 补充说明：小号 11（比正文小一号）
  constexpr float kHistBodyLineH = 20.0f;
  constexpr float kHistNoteLineH = 17.0f;
  constexpr float kHistNoteIndent = 8.0f;
  constexpr float kHistGap = 12.0f;    // 条目之间的间距
  struct HistoryLayout {
    std::vector<std::string> body;
    std::vector<std::string> note;
  };
  const float hist_text_x = l_x + 16 + kHistVerW;
  const float hist_avail = l_w - 32 - kHistVerW;
  const int hist_shown = st.settings.history_expanded ? version_history::kEntryCount : 1;
  std::vector<HistoryLayout> hist_layout;
  hist_layout.reserve(static_cast<std::size_t>(hist_shown));
  for (int i = 0; i < hist_shown; ++i) {
    HistoryLayout item;
    std::string body_text;
    std::string note_text;
    split_trailing_note(version_history::kEntries[i].text, body_text, note_text);
    item.body = render::wrap_text(*canvas, body_text, kHistBodyFont, hist_avail, 4);
    if (!note_text.empty()) {
      item.note = render::wrap_text(*canvas, note_text, kHistNoteFont, hist_avail - kHistNoteIndent, 2);
    }
    hist_layout.push_back(std::move(item));
  }
  float hist_h = 0.0f;
  for (const auto& item : hist_layout) {
    hist_h += static_cast<float>(std::max<std::size_t>(1, item.body.size())) * kHistBodyLineH;
    if (!item.note.empty()) {
      hist_h += 3.0f + static_cast<float>(item.note.size()) * kHistNoteLineH;
    }
    hist_h += kHistGap;
  }
  // 卡片内布局：版本行（12） / 升级状态（34） / 许可与快捷键（56） / 活动按钮（28） /
  //              分隔线（80） / 「版本历史」标题行（92..120） / 条目（从 124 起）
  constexpr float kHistTop = 124.0f;
  const float card_h = kHistTop + hist_h + 8.0f;
  render::draw_card(*canvas, RectF(l_x, y, l_w, card_h));
  render::draw_text(*canvas, std::string("睡鼠管家 v") + DORMOUSE_VERSION + " · C++20 / Win32",
            l_x + 16, y + 12, 0, p.text_primary);

  // 升级状态一行说清：不可用 / 升级中 / 上次失败 / 有新版 / 闲
  std::string update_desc;
  Color update_color = p.text_tertiary;
  if (!updater::enabled()) {
    update_desc = "当前构建未内置云端端点，无法检查更新";
  } else if (st.update.installing) {
    update_desc = "正在下载新版本，完成后会自动重启";
    update_color = p.accent;
  } else if (!st.update.error.empty()) {
    update_desc = "上次升级未完成：" + st.update.error;
    update_color = p.danger;
  } else if (st.update.has_update()) {
    update_desc = "可升级到 v" + st.update.release.version + "，点击「立即升级」";
    update_color = p.accent;
  } else {
    update_desc = "启动后会自动检查；有新版本时提示，点一下即可升级";
  }
  render::draw_text(*canvas, render::ellipsize(*canvas, update_desc, 5, l_w - 160), l_x + 16, y + 34, 5, update_color);
  render::draw_text(*canvas, "Ctrl+1..6 切换页面，Ctrl+N 新建计划", l_x + 16, y + 56, 5,
            p.text_tertiary);

  Button update_btn;
  update_btn.style = BtnStyle::Standard;
  update_btn.enabled = updater::enabled() && !st.update.installing;
  // 只有在能查（端点已编译进来）且确实查到新版时才给「立即升级」，
  // 否则显示「检查更新」——避免出现「有新版但按钮不可点」这种自相矛盾的状态。
  if (updater::enabled() && st.update.has_update()) {
    update_btn.text = "立即升级";
    update_btn.icon = icons::DOWN;
    update_btn.style = BtnStyle::Accent;
    update_btn.rect = RectF(l_x + l_w - 120, y + 28, 104, 30);
    draw_canvas_command_button(fc, update_btn, CMD_UPDATE_SHOW);
  } else {
    update_btn.text = "检查更新";
    update_btn.rect = RectF(l_x + l_w - 120, y + 28, 104, 30);
    draw_canvas_command_button(fc, update_btn, CMD_SET_CHECK_UPDATE);
  }

  // 版本历史：分隔线 + 标题 + 展开/收起（标题行与右侧按钮同一水平中心）
  render::draw_hline(*canvas, l_x + 16, l_x + l_w - 16, y + 80, p.stroke_control);
  render::draw_text(*canvas, "版本历史", l_x + 16, y + 90, 1, p.text_primary);
  Button hist_btn;
  hist_btn.text = st.settings.history_expanded ? "收起" : "展开全部";
  hist_btn.style = BtnStyle::Subtle;
  hist_btn.tooltip = st.settings.history_expanded
                         ? "只显示最新版本的改动"
                         : std::string("显示全部 ") + std::to_string(version_history::kEntryCount) +
                               " 个版本的改动（新版本在上）";
  hist_btn.rect = RectF(l_x + l_w - 104, y + 84, 88, 28);
  draw_canvas_command_button(fc, hist_btn, CMD_SET_HISTORY_TOGGLE);

  float hy = y + kHistTop;
  for (std::size_t i = 0; i < hist_layout.size(); ++i) {
    const version_history::Entry& entry = version_history::kEntries[i];
    // 版本号只在条目首行画一次：续行缩进到正文列，读起来是一段而不是重复的版本号。
    render::draw_text(*canvas, std::string("v") + entry.version, l_x + 16, hy, 5, p.accent, true,
              kHistBodyLineH);
    const std::vector<std::string>& body = hist_layout[i].body;
    if (body.empty()) {
      render::draw_text(*canvas, render::ellipsize(*canvas, entry.text, kHistBodyFont, hist_avail), hist_text_x, hy,
                kHistBodyFont, p.text_secondary);
    } else {
      for (std::size_t li = 0; li < body.size(); ++li) {
        render::draw_text(*canvas, body[li], hist_text_x, hy + static_cast<float>(li) * kHistBodyLineH,
                  kHistBodyFont, p.text_secondary);
      }
    }
    hy += static_cast<float>(std::max<std::size_t>(1, body.size())) * kHistBodyLineH;
    const std::vector<std::string>& note = hist_layout[i].note;
    if (!note.empty()) {
      hy += 3.0f;
      for (std::size_t li = 0; li < note.size(); ++li) {
        render::draw_text(*canvas, note[li], hist_text_x + kHistNoteIndent,
                  hy + static_cast<float>(li) * kHistNoteLineH, kHistNoteFont, p.text_tertiary);
      }
      hy += static_cast<float>(note.size()) * kHistNoteLineH;
    }
    hy += kHistGap;
  }
  y += card_h + 14;

  return y;
}

}  // namespace gui
