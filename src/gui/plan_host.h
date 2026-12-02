// 计划持久化宿主：%APPDATA%\hibernate-ctl\plans.json 的读入 / 剪枝 / 落盘。
//
// 为什么要有这一层（而不是让 scheduler 自己写文件）：
//   · scheduler 是纯内存 + 调度线程，它连 <windows.h> 之外的宿主环境都不该知道；
//     让它碰文件会把「调度 500ms 一拍」与「磁盘 IO」耦在一起，单测也没法独立链接；
//   · 文件读写只在 **UI 线程**发生（与 settings_host 同一约定）：调度线程不碰磁盘，
//     因此休眠/唤醒这种「进程被冻结」的路径永远不会卡在半个文件写上。
//
// 判脏方式：比较 scheduler::SchedulerApp::revision()。任何计划变更（含调度线程造成的
// 「已执行」与重复日程续排）都会推进它 —— 比在每个命令点手工标脏更不容易漏。
// 落盘走 2s 防抖（连点「8 小时后」只写一次），窗口销毁前由 window.cpp 强制 flush。
#pragma once

#include "gui/ui_state.h"

namespace scheduler {
class SchedulerApp;
}

namespace gui::plan_host {

// 启动恢复：读 plans.json（缺失 / 损坏按空处理）→ 7 天剪枝 → restore_plans 尽力重布防。
// 有布防失败的条目时给一次 Toast 说明（用户需要知道「计划回来了但闹钟没设上」）。
// 幂等：重复调用只会把文件里的条目再收一遍（restore_plans 会因 id 冲突重新分配，
// 因此**只应在启动时调用一次**）。
void init(UiState& st, scheduler::SchedulerApp& app);

// 每拍调用（主窗口 WM_TIMER 心跳）：revision 变化则标脏并起防抖，到期则落盘。
void tick(UiState& st, scheduler::SchedulerApp& app);

// 立即落盘（窗口销毁 / 退出前调用），并复位防抖状态。
void flush(UiState& st, scheduler::SchedulerApp& app);

}  // namespace gui::plan_host
