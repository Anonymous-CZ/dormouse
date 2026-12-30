// 命令分派：把原先写在窗口过程里的 250 行 switch 收口到这里，
// 按命令来源拆成导航 / 主页 / 计划 / 唤醒 / 设置 / 对话框六个分部函数。
#pragma once

#include "gui/power_countdown.h"
#include "gui/ui_ids.h"
#include "gui/ui_state.h"

namespace scheduler {
class SchedulerApp;
}

namespace gui {

// 对话框自己的命令（模态屏蔽：对话框打开时其余命中一律忽略）。
// 升级对话框的两个按钮同属模态命令，否则「稍后」按下时遮罩会把命中屏蔽成 CMD_NONE。
// CMD_DLG_CONFIRM 自休眠 / 睡眠改为「点击即倒计时」后由撤销唤醒 / 撤销休眠两个确认框使用。
inline bool is_dialog_command(Cmd id) {
  // 「选择时刻」面板的格子命令（3.15.0）在这里是**放行与路由一致**的：面板的交互逻辑就写在
  // on_dialog_command 里（不像 3.14.1 的软件候选行 —— 那个属于计划中心，只该放行、不该路由）。
  return id == CMD_DLG_CONFIRM || id == CMD_DLG_CANCEL || id == CMD_DLG_EXECUTE ||
         id == CMD_UPDATE_INSTALL || id == CMD_UPDATE_LATER || is_time_picker_cmd(
                                                                 static_cast<int>(id));
}

// 模态遮罩的**放行**判据（window.cpp 的三个命中入口用）。它与 is_dialog_command 刻意分开：
//   · is_dialog_command =「这条命令由对话框自己处理」→ 路由进 on_dialog_command；
//   · passes_dialog_modal =「弹层开着时这条命中也该照常派发」→ 只是不让模态把它改写成
//     CMD_NONE，派发去向仍由 dispatch_command 的既有分支决定。
// 「选择目标软件」弹层的候选行属于后者：漏了它，点击会被静默抹掉（表现为「点软件名没反应」）；
// 而把它塞进 is_dialog_command 则会**路由错**地方 —— 候选行的处理在 on_plan_center_command 里
// （要回填 program_id 并关闭弹层），交给对话框处理器同样毫无反应（3.14.1 实机踩过这个坑）。
inline bool passes_dialog_modal(Cmd id) {
  return is_dialog_command(id) || is_plan_program_cmd(static_cast<int>(id));
}

// ── 休眠 / 睡眠 10 秒倒计时 ──
//
// 三个触发点（首页按钮 / 托盘菜单 / 远程指令）全部收敛到 begin_power_countdown，
// 判定逻辑在 gui/power_countdown.h（纯函数 + 单测）。
// 刻意不做「任意键鼠输入即取消」：取消只认倒计时对话框上的「取消」按钮与 Esc ——
// 远程无人值守时鼠标抖动 / 键盘回弹会把一次已在途的电源动作静默取消掉。
//
// 起倒计时。重复调用按「重新计时」处理（连点 / 重复下发都等于重新开始 10 秒）。
// from_remote=true 时通知文案点明来源是远程指令、置顶浮层也会画出来源徽章。
// countdown_ms 默认 10 秒；只有调试干跑（--debug-no-suspend=N）会传别的值，
// 文案里的秒数取同一份，保证「说几秒就是几秒」。
void begin_power_countdown(UiState& st, const std::string& action, bool from_remote = false,
                           int64_t countdown_ms = power_countdown::kCountdownMs);

// 「取消」按钮与 Esc 的唯一收口点：关闭当前对话框；关掉的若是倒计时，额外播报
// 「已取消 X」。其余对话框（撤销唤醒定时器）只关闭、不播报。
void cancel_power_countdown(UiState& st);

// 执行电源动作（倒计时到期 / 对话框「立即 X」按钮共用）。
// 执行一次电源动作（休眠 / 睡眠）。app 用于在动作前撤下「唤醒后保持电脑不休眠」窗口
// —— 那个窗口挂着的 ES_SYSTEM_REQUIRED 会让显式休眠被系统拒绝（见 power.h 的约定）。
void execute_power_action(UiState& st, scheduler::SchedulerApp& app);

// 快捷创建「N 分钟后休眠」（主页快捷卡与托盘菜单共用）。
void quick_hibernate(scheduler::SchedulerApp& app, int minutes);

// 发起一次手动升级检查（设置页「检查更新」按钮与托盘菜单共用）。
// 端点未编译进二进制时只给提示，不入队。
void request_update_check(UiState& st);

// 创建唤醒计划（主页 / 唤醒页的快捷按钮共用，失败弹 Toast）。
// 3.10.0 起唤醒定时器**多条并存**：本函数只追加一条，既不撤销既有布防，也不触碰其它计划
// 的重复日程（不再有全局重复日程可清）。
void create_wake(UiState& st, scheduler::SchedulerApp& app, int64_t due_ms,
                 const std::string& label);

// 定点唤醒（一次性 / 每天 / 工作日 / 每周指定星期，可选限定次数）。读 st.wake_at、
// st.wake_repeat_sel、st.wake_repeat_weekdays 与 st.wake_repeat_count：
// 组装 wake_repeat::Spec → 算下一次到点 → 布防 → 把这条日程打在**新建的那一条**上
// （app.mark_wake_repeating(Spec)）。时刻非法 / 没勾星期 / 次数非法 / 布防失败都弹 Toast
// 并返回 false。
// 顺序不可颠倒：后端把「布防」与「打重复标记」分成两步，id 只有布防成功才拿得到。
bool create_repeat_wake(UiState& st, scheduler::SchedulerApp& app);

// ── 唤醒定时器电源策略（唤醒页）──
// 入队一次策略探测（进入唤醒页、插拔电源后调用）。判定纯逻辑在 src/wake_policy.h，
// 系统调用（powercfg + GetSystemPowerStatus）在 display_host 工作线程执行，
// 结果经 kMsgDisplayResult 落到 UiState::wake_policy。已在途时静默忽略。
void request_wake_policy(UiState& st);

// ── 显示与音量页 ──
// 请求重读真值（进入页面时由 on_paint 触发，或用户点「刷新」）。已在途时不重复入队。
void request_display_refresh(UiState& st);

// 主音量滑块：把本地值下发给设备（松手 / 点步进按钮时调用）。
// 拖动过程中刻意不下发：WASAPI 写入有速率限制。亮度例外（拖动时实时下发，见
// preview_display_brightness_row）。
void commit_display_volume(UiState& st);

// 逐屏下发亮度：monitor_index 取 display::MonitorBrightness::index（= 该屏在枚举顺序里的
// 下标）。快捷面板「每块屏一行滑块」用它 —— 面板只有快照没有行号，必须按键查一次。
// 越界值会被 display::set_brightness 当成「全部屏」，所以查不到就宁可不下发。
void commit_display_brightness_for(UiState& st, int monitor_index, int value);

// 逐屏下发亮度（按行号）：显示页「每块屏一行滑块」用它。
// row 是 dp.monitors 的下标，行号与 display::MonitorBrightness::index 同源（真值列表按
// index 升序），越界直接忽略。
void commit_display_brightness_row(UiState& st, int row, int value);

// 拖动亮度滑块时每移动一次就下发一次（实时预览）：亮度要跟着滑块走，不能等松手。
// 与 commit_* 的区别是不复位 drag_active（拖动还在继续）。display_host 的操作槽是
// 覆盖式合并的：连续入队只留最新一次，不会真的每像素写一次 DDC。
void preview_display_brightness_row(UiState& st, int row, int value);

// 逐会话下发（软件音量）。row 是 dp.sessions 的行号。
// 目标以 (pid, session_id) 交给后台执行器定位：会话列表随时在变，行号只在本帧有效。
// 会话已结束（工作线程找不到）时回投失败，页面写 dp.error 并弹一次 Toast。
void commit_display_session_volume(UiState& st, int row, int value);
void toggle_display_session_mute(UiState& st, int row);

// 音量卡片的「展开 / 收起」。展开时顺带入队一次**只枚举会话**的轻量刷新
// （见 display_host::request_session_refresh）——不要用 request_display_refresh：
// 那会顺带做一轮 DDC/WMI 读取，而这次交互根本不需要亮度值。
void toggle_display_volume_expanded(UiState& st);

// 亮度卡片的「屏幕信息」展开 / 收起（3.18.0）。与 toggle_display_volume_expanded 同构：
// 只在**展开时**入队一次只采身份的轻量刷新（display_host::request_monitor_info_refresh），
// 收起不清数据（下次展开先显示上一次的字段，结果回来后覆盖）。
// 不要用 request_display_refresh：那次会顺带做一轮 DDC/WMI 亮度读取（单屏可阻塞数百
// 毫秒），而信息块里的亮度字段取的是页面已有的那份真值，不需要重读。
void toggle_display_monitor_info_expanded(UiState& st);

// ── 声音锁（分频段实时检测 + 宽带压制，见 src/sound_lock.h）──

// 开关：翻转生效值（sound_lock 的进程级原子量，音频线程读它）并防抖落盘。
// 界面字段 dp.sound_lock_on 只是镜像，两个窗口（显示页 / 快捷面板）共用同一个动作。
void toggle_display_sound_lock(UiState& st);

// 门限（drag 松手时调用）：把 dp.sound_lock_limit 规范化后写进生效值并防抖落盘。
// 拖动过程中不必调它 —— 音频线程读的是原子量，实时改写由拖拽路径直接下发即可。
void commit_display_sound_lock_limit(UiState& st);

// 响应速度档位（点击档位格时调用）：切档位后立刻按新档位生效并防抖落盘。
// 说明：切到「自定义」不会改变当前手感 —— 自定义滑块的起点就是当前生效值，
// 用户拖动滑块才会变（避免「一切到自定义音量手感突然变了」这种意外）。
void set_display_sound_lock_preset(UiState& st, sound_lock_math::ResponsePreset preset);

// 响应速度的自定义数值（两条滑块：拖动中实时生效，松手时调用本函数规范化 + 防抖落盘）。
// 界面镜像会被回读成**生效值**（档位表的数值与用户填的值都经由它显示），因此显示与实际
// 压制永远是同一个数。
void commit_display_sound_lock_speed(UiState& st);

// 峰值灵敏度档位（点击档位格时调用）：改镜像 + 写 sound_lock 的原子量 + 防抖落盘。
// 它是普通点击（不是滑块），选中即刻生效；音频线程每拍读原子量，因此无需重开采集。
// **默认档是「关闭」**：不在用户没选过的情况下用新算法改变既有听感。
void set_display_sound_lock_peak_sense(UiState& st, sound_lock_math::PeakSense sense);

// 声音锁状态文案（显示页与快捷面板共用一份）。
// 两个窗口各写一套措辞迟早会漂移成「同一件事两种说法」，而这种漂移在截图上很难回归。
std::string sound_lock_status_text(const DisplayPageState& dp);

// 当前状态「画出来会长什么样」的快照（只含影响像素的字段），供表头定时器判断
// 「这一拍还需不需要重绘」——见 sound_lock_math::same_meter_pixels。
sound_lock_math::MeterPixels sound_lock_meter_pixels(const DisplayPageState& dp);

// ── 息屏按钮的 3 秒恢复窗口 ──
//
// 只有本机 GUI 的「息屏」按钮（显示页 + 快捷面板）走倒计时；云端下发的 monitor_off
// 仍立即执行，回执语义不变。判定逻辑在 gui/monitor_off_countdown.h（纯函数 + 单测）。
//
// 第一次调用立即息屏并打开 3 秒恢复窗口。
void begin_monitor_off_countdown(UiState& st);
// 在 3 秒窗口到期后收起恢复状态。鼠标和键盘输入不会改变状态。
void tick_monitor_off_countdown(UiState& st);
// 主动取消窗口（换页 / 退出等）。by_input 仅为兼容既有调用点保留。
void cancel_monitor_off_countdown(UiState& st, bool by_input);
// 息屏按钮的单按钮切换：窗口内再次点击点亮，其他情况开启新一轮息屏窗口。
void toggle_monitor_off_button(UiState& st);

// 息屏提示是否仍在展示期内（含「已点亮显示器」的淡出窗口）。
// 显示页与快捷面板共用同一份时效判定 —— 它也决定这两个窗口要不要按 5Hz 重绘。
bool monitor_off_hint_active(const DisplayPageState& dp, int64_t now);
// 就地提示文案（空 = 无提示）。刻意与「是否显示」分开：面板按优先级挑文案，
// 页面用同一份文本，改文案只改一处。
std::string monitor_off_hint(const DisplayPageState& dp, int64_t now);
// 息屏恢复窗口剩余秒数（向上取整，无在途窗口为 0）。显示页与面板的按钮文案
// 共用它，免得两处各写一份取整规则而出现 3/2 秒的错位。
int monitor_off_remaining_seconds(const DisplayPageState& dp, int64_t now);

// 快捷面板命令（静音 / 息屏 / 退出）。
// 面板是独立顶层窗口，命令 ID 落在 kQuickPanelCmdBase 段、**不经过** dispatch_command
// （那个入口的谓词全是主窗口命中表的），由面板窗口过程把命中 id 直接交到这里。
void on_quick_panel_command(Cmd id, UiState& st);

// 置顶倒计时提醒浮层命令（取消倒计时 / 取消计划 / 知道了）。
// 同面板：浮层是独立顶层窗口，命令 ID 落在 kPowerAlertCmdBase 段，不经过 dispatch_command。
void on_power_alert_command(Cmd id, UiState& st, scheduler::SchedulerApp& app);

// 处理一次点击命中。
void dispatch_command(Cmd id, UiState& st, scheduler::SchedulerApp& app, HWND hwnd);

// ── 全局热键（3.16.0）──
//
// 钩子线程只投递动作编号（kMsgHotkey），落地点在这里。它**逐字复用**显示页那对
// commit_display_volume / commit_display_brightness_row，因此自动继承三样既有能力：
//   · display_intent 的在途意图（结果回来前滑块不会被过期真值拉回，连按滚轮时数字不跳）；
//   · display_host 的覆盖式合并队列（连续滚动时 DDC 写入自动收敛成一次，respecting 固件速率限制）；
//   · request_apply 的后台执行（DDC / WASAPI 的慢调用绝不进 UI 线程）。
//
// 与声音锁的关系：声音锁压的是**逐软件会话音量**，主音量是端点音量，两者是不同通道。
// 因此热键调主音量不需要任何特殊处理 —— 它和拖动主音量滑条走同一条路径，声音锁的压制
// 逻辑照常在会话层生效。「热键绕过声音锁」这个担心在实现上不成立。
void apply_hotkey(UiState& st, hotkey_math::Action action);

// 设置页的全局热键命令：开关 / 触发方式切换 / 录制 / 清除 / 步进档位 / 恢复默认。
void on_hotkey_command(Cmd id, UiState& st);

// 录制捕获（由窗口过程在 WM_KEYDOWN / WM_SYSKEYDOWN / WM_SYSKEYUP 里调用）。
//
// 两种触发方式的提交时机**故意不同**，因为滚轮类没有「按下就完成」这个事件：
//   · 键盘触发：非修饰键**按下**即提交（按住 Ctrl 再按 K，第二个事件带齐全部信息）；
//   · 滚轮触发：修饰键**抬起**时提交，用「最近一次按下时的快照」。
//     若按下即提交，「Ctrl+K」根本录不出来 —— 按下 Ctrl 的那一下就结束了；而抬起时提交
//     用的是按下瞬间的快照，所以「先按 Ctrl 再按 Shift 然后松一个」也能得到 Ctrl+Shift。
// 返回 true 表示这个按键已被录制流程消费（调用方要据此吞掉它，别再走内置快捷键）。
bool capture_hotkey_key(UiState& st, int vk, bool sys_key, bool key_down);

// 退出录制态（Esc / 超时 / 提交后）。同时让全局键盘钩子恢复拦截。
void cancel_hotkey_recording(UiState& st);

// 录制超时兜底（由 kTimerUI 心跳调用，5 秒到点自动退出录制）。
// 没有它，用户点完「录制」去干别的，录制态会一直挂着并吞掉所有按键。
void expire_hotkey_recording(UiState& st, int64_t now);

// 收到 kMsgHotkeyStatus（钩子装 / 卸结果）：刷新界面镜像，失败时弹一次 Toast。
void handle_hotkey_status(UiState& st);

// ── 工具栏设置页命令（3.42.0）──
// 每行命令编码见 ui_ids.h 的 kToolbarSlot*。toggle / record / clear-key / up / down。
void on_toolbar_command(Cmd id, UiState& st);

// ── 数据页命令（3.43.0）──
// 槽位编码见 ui_ids.h 的 kDataPageSlot*（三档布局 / 三档区间 / 刷新 / 重置今日）。
// 键帽命中段（data_key_cmd）也走这里：只用于悬浮提示，点击不做任何事 —— 但必须认下这一段，
// 否则会落到计划中心的兜底分支（与性能监控 / 全局热键同一条注意事项）。
void on_data_command(Cmd id, UiState& st);
// 录制工具项快捷键（由窗口过程在 WM_KEYDOWN / SYSKEYDOWN 调用）。
// 返回 true 表示该按键已被录制流程消费（调用方据此吞掉，别再走内置快捷键）。
bool capture_toolbar_shortcut_key(UiState& st, int vk, bool key_down);
void cancel_toolbar_recording(UiState& st);
void expire_toolbar_recording(UiState& st, int64_t now);

// ── 临时禁用鼠标 / 键盘（3.21.0）──
//
// 落地链路（与全局热键同构）：
//   设置页命中 → on_input_lock_command（本机点击，走 3 秒反悔窗口）
//   云端指令   → cloud_link 直接调 input_lock::apply（无人值守，反悔窗口无意义）
//   紧急组合   → 键盘钩子投递 kMsgInputLockUnlock → handle_input_lock_unlock
//   电源/会话  → window.cpp 直接调 release_input_lock
// 所有解除路径都收敛到 release_input_lock，任何一条自己写「清状态」都会漏掉某个字段。
//
// **生效值在 input_lock 的进程级原子量上**，UiState::input_lock 只是镜像
// （与 hotkey_host / sound_lock 同一约定；存第二份副本就一定会漂）。

// 设置页的键鼠禁用命令：两个开关 / 立即解除 / 取消反悔窗口 / 应用时长。
void on_input_lock_command(Cmd id, UiState& st);

// 每拍推进（kTimerUI 心跳）：反悔窗口到期落地、锁定到期自动解除、取消提示过期清文案。
void tick_input_lock(UiState& st);

// 亚秒内容：反悔窗口在途（3 秒倒计时要跳秒、到期要准 → 心跳必须留在 200ms 档）。
bool input_lock_subsecond(const UiState& st);

// 秒级动态内容：设置页正在显示剩余时间 / 取消提示（跨秒重绘即可，不需要 5Hz）。
bool input_lock_second_ticker(const UiState& st);

// 收到 kMsgInputLockUnlock（紧急组合被按下）：解除并播报。
void handle_input_lock_unlock(UiState& st);

// 收到 kMsgInputLockStatus（钩子装 / 卸结果）：回读镜像；请求了但没挂上 → 回滚 + Toast。
void handle_input_lock_status(UiState& st);

// 解除键鼠禁用（所有路径的唯一解除入口）。reason 为空 = 静默解除（进程退出等）。
// 幂等：本来就没锁时只清界面镜像，不播报。
void release_input_lock(UiState& st, const char* reason);

// 键盘快捷键（Ctrl+1..4 切页 / Ctrl+N 新建）。返回是否有状态变化需要刷新 EDIT 可见性。
bool dispatch_shortcut(int vk, bool ctrl, UiState& st);

}  // namespace gui
