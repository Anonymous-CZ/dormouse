// 设置状态：读入 / 落盘（含防抖）/ 注册表自启 / 主题应用 / 剪贴板。
#pragma once

#include <string>

#include "gui/ui_state.h"

namespace gui::settings_host {

// 启动时从 config.toml 读入全部设置项（含主题）。
void load(UiState& st);

// 立即落盘。
void persist(UiState& st);

// 防抖落盘：合并短时间内的多次修改，2 秒后由 WM_TIMER 统一 flush。
// 原先每次拨动开关都直接读写一次配置文件。
void schedule_persist(UiState& st);

// 到期落盘（WM_TIMER 与窗口销毁时调用；未到期的修改也会被写入）。
void flush_persist(UiState& st);

// 应用「拉取间隔」输入框的值。成功更新生效值并落盘，返回 true。
bool apply_cloud_poll_interval(UiState& st);

// 应用「上报间隔」输入框的值（向云端同步能力状态，默认 60s，最低 5s）。
// 成功更新生效值并落盘，返回 true。
bool apply_cloud_push_interval(UiState& st);

// 应用「执行前提醒」的提前量（秒，0 = 关闭）。成功更新生效值并落盘，返回 true。
// 生效值落在 power_remind 的原子量上（调度线程读它），不是 UiState 的副本。
bool apply_remind_lead(UiState& st);

// 应用「唤醒后保持清醒」时长（分钟，0 = 关闭）。成功更新生效值并落盘，返回 true。
// 生效值落在 wake_keepawake 的进程级原子量上（调度线程读它），不是 UiState 的副本。
bool apply_wake_keep_min(UiState& st);

// 应用「闲置检测」的配置（动作 / 时长 / 调低目标）。幂等，读配置与改配置后都要走它。
// 生效值是 UiState::idle_watch 里那一份（判定全在 UI 线程，没有跨线程副本）。
void apply_idle_watch(UiState& st);

// ── 临时禁用鼠标 / 键盘（3.21.0）──
//
// 三条约定与本文件其余设置项同款：
//   · 生效值在 input_lock 的进程级原子量上（钩子线程读它），UiState::input_lock 只是镜像；
//   · persist 写的是**生效时长**，不是用户还没点「应用」的输入框原文；
//   · 只落盘时长，**启用状态绝不落盘** —— 本功能是临时的，重启即解除。

// 从 input_lock 的原子量回读界面镜像（apply / release / 装钩结果之后都要走它）。
void refresh_input_lock(UiState& st);

// 应用输入框里的禁用时长（分钟，1~120）。解析失败时 Toast 报错并返回 false
// （不改生效值、不落盘 —— 静默钳制会让用户以为自己设的时间生效了）。
// **锁定中改时长 = 以新时长重新计时**（等价延长 / 缩短），并回读新的截止时刻。
bool apply_input_lock_minutes(UiState& st);

// ── 性能监控 / 高温守卫（3.20.0）──
//
// 三条约定与本文件其余设置项同款，别在这里破例：
//   · persist 写**生效值**（UiState::metrics 里那一份），不是用户还没点「应用」的输入框原文；
//   · 读配置时缺键 / 手改坏一律退默认（旧版配置升上来 = 守卫关闭，无需迁移代码）；
//   · 归一收口在 apply_metrics_config()，读配置与改配置之后都走它。

// 归一阈值 / 倒计时并回填输入框。幂等。0 = 该项判据关闭（与 idleMinutes 同一语义）。
void apply_metrics_config(UiState& st);

// 四条「输入框 + 应用」。解析失败时 Toast 报错并返回 false（不改生效值、不落盘），
// 与 apply_wake_keep_min 同一策略 —— 静默钳制会让用户以为自己设的值生效了。
bool apply_metrics_cpu_max(UiState& st);
bool apply_metrics_gpu_max(UiState& st);
bool apply_metrics_fan_max(UiState& st);
bool apply_metrics_notify_sec(UiState& st);

// ── 全局热键（3.16.0）──
//
// 四个动作的绑定、整组开关、每格步进。三条约定（与本文件其余设置项同款，别在这里破例）：
//   · 生效值在 hotkey_host 的原子量上（钩子线程读它），UiState 里的是界面镜像；
//   · persist 写的是**生效值**，不是用户还没点「应用」的输入框原文；
//   · 读配置时缺键 / 手改坏一律退默认（旧版配置升上来 = 功能关闭，无需迁移代码）。

// 把当前生效值（开关 / 步进 / 4 条绑定）写进 hotkey_host 并按需装卸钩子。幂等。
// 每次改动绑定或开关后都要走它 —— 界面镜像改了但不接线，等于这个开关没接线。
void apply_hotkey(UiState& st);

// 「恢复默认绑定」：4 条绑定与步进回到出厂值并落盘。**不动开关** ——
// 「恢复默认」理应只管绑定，把用户明确打开的总开关一起关掉会让人以为功能坏了。
void reset_hotkey_defaults(UiState& st);

// 设置每格步进（会被归一到 1/2/5/10 四档之一）并落盘。返回实际生效的档位。
int set_hotkey_step(UiState& st, int percent);

// 翻转总开关。装钩失败时自动弹回关闭并落盘 —— 让「开关显示开着但热键没反应」
// 这种自相矛盾的状态不成立。
void toggle_hotkey(UiState& st);

// 注册表开机自启（HKCU\...\Run，值名 dormouse）。
void apply_autostart(bool enable);

// 依据主题模式（亮/暗/跟随系统）刷新当前 Palette（同时把主题同步到窗口的非客户区，见下）。
void apply_theme(const UiState& st);

// 把「当前生效主题」同步到主窗口的系统标题栏（DWM 暗色标题栏）。
// apply_theme() 内部已会调用它，但**主窗口创建之前**那次调用是空操作，因此建窗后必须
// 再显式调一次，否则启动首帧仍是亮色标题栏（深色模式下会闪一下白）。无窗口时空操作。
void apply_titlebar_theme();

// 复制文本到剪贴板并弹 Toast。
void copy_to_clipboard(HWND hwnd, const std::string& text);

}  // namespace gui::settings_host
