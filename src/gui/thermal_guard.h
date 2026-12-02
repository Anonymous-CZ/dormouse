// 高温守卫的运行时（UI 线程驱动）。
//
// 与 idle_watch 同一分工：本模块是「时间到了做什么」—— 它有自己的每拍状态机推进
//（越线确认 / 倒计时 / 触发 / 冷却），而「用户点了什么」在 commands.cpp。
//
// 线程约定：**全部函数只在 UI 线程调用**（tick 来自 window.cpp 的 kTimerUI 心跳，
// cancel 来自命令分发）。判据全部来自 metrics_host 的加锁快照，本模块不碰任何系统调用。
//
// 与调度器的关系（本模块最容易写错的地方）：
//   保持清醒靠调度线程上的 SetThreadExecutionState(ES_SYSTEM_REQUIRED) 顶着，
//   而 SetThreadExecutionState **按线程生效** —— UI 线程清不掉调度线程的请求。
//   因此触发时只能调 scheduler::request_end_keep_awake() 置标志，由调度线程落地；
//   而「执行电源动作」必须**等它确实清掉之后**再做（不是等一段时间）。
//   多等 500ms 无所谓，抢在它之前休眠会直接踩中「系统被自己顶着不睡」。
#pragma once

#include "gui/ui_state.h"
#include "scheduler.h"

namespace gui {
namespace thermal_guard {

// 每拍推进（kTimerUI 200ms 调用）。
void tick(UiState& st, scheduler::SchedulerApp& app);

// 用户取消在途倒计时（性能页的「取消」按钮）。取消后必须重新确认满才会再次介入。
void cancel(UiState& st);

// 守卫是否**需要**采样线程在跑（性能页没打开时，只靠它决定要不要采）。
// 没有它，「开着守卫但没开性能页」的机器上守卫会永远拿不到读数 —— 静默失效。
// app 是非 const 引用：keep_awake_active() 要取调度器的互斥量，它本身不是 const
//（把 SchedulerApp 的方法标 const 会误导——它读的是受锁保护的可变状态）。
bool needs_metrics(const UiState& st, scheduler::SchedulerApp& app);

// --debug-thermal=N 的干跑开关：强制判定为越线、放行保持清醒门控、并把倒计时改成 N 秒。
// 三处一起覆盖是刻意的 —— 只覆盖越线的话这条链路根本走不到：
//   · 门控：没有真的 RTC 唤醒过，保持清醒窗口不会存在，守卫永远停在「待命」；
//   · 越线：不能为了验收真的把机器烧到 80℃；
//   · 倒计时：默认 30 秒，验收时希望更快。
// **只影响判定输入，不改任何配置值**（不落盘），退出即失效。
// 越线确认（thermal_guard_math::kConfirmSec）刻意**不**跳过：那正是要验收的那段时序。
// 0 = 关闭。main.cpp 会同时置 power_remind 的干跑标志，因此不会真的休眠。
void set_debug_thermal_seconds(int seconds);
int debug_thermal_seconds();

}  // namespace thermal_guard
}  // namespace gui
