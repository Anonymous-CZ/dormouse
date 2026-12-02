// 定时亮度计划的宿主（3.22.0）：读盘 / 到期判定 / 落盘，全部在 **UI 线程**。
//
// 为什么照 program_host 另起一个宿主，而不是扩展 scheduler::Action：
//   · scheduler 的 Action 是电源动作（休眠 / 睡眠 / 唤醒），唤醒还要布 RTC 闹钟；
//     加一条「亮度」会让 plans.json、提醒浮层、保持清醒判定、计划中心全多出一条无关分支；
//   · 更硬的原因在 tick 的耗时预算：调度线程 500ms 一拍、且 scheduler.cpp 刻意不碰 Win32。
//     DDC/WMI 单屏读写就要数百毫秒，放在调度线程里会把所有电源计划一起拖慢。
//
// 线程模型（与 program_host 同款）：
//   UI 线程：命令层增删改 → 修订号自增 → 2s 防抖落盘；
//            kTimerUI 心跳调 tick() 判定到期 → 只调 display_host 的**入队**接口。
//   工作线程（display_host）：串行执行真正的 DDC/WMI 写入，结果照既有 kMsgDisplayResult 回投。
//   本模块**绝不**直接调 display::set_brightness —— 那会卡住整个窗口。
//
// 存储：%APPDATA%\hibernate-ctl\brightness-schedules.json（与 plans.json 同一取向：
// 带 next_run / last_run 的运行数据不塞进人手改的 config.toml）。纯逻辑在
// src/bright_schedule_store.h，可由单测独立链接。
#pragma once

#include <string>

#include "gui/ui_state.h"

namespace gui::bright_schedule_host {

// 启动恢复：读盘 → 字段归一 → 已过期的条目顺延（重复）或标记过期（一次性）。
// 只应在启动时调用一次。
void init(UiState& st);

// 每拍调用（主窗口 WM_TIMER 心跳）：
//   1) 修订号变化则起 2s 防抖，到期写盘；
//   2) 收集本拍到期的条目，**批量**入队 display_host（apply 槽是覆盖式的，逐条发只剩最后一条）。
void tick(UiState& st);

// 立即落盘（窗口销毁 / 退出前调用）。没有未写入的变更时是空操作。
void flush(UiState& st);

// 由当前表单创建一条计划。失败返回 false 并把原因写进 st.bright_schedule.error
//（时刻非法 / 亮度越界 / 每周没勾星期 / 条目已满），成功则清空错误并关闭表单。
bool save_form(UiState& st);

// 取消（删除）一条计划。返回是否命中。
bool cancel_entry(UiState& st, const std::string& id);

// 标记集合已变更：修订号自增 + 重建列表行缓存 + 起防抖落盘。
// 所有增删改路径都必须经过它，否则界面不刷新（或重启后计划变样）。
void mark_changed(UiState& st);

// 重建列表行缓存（仅在修订号变化时才会真的重拼字符串）。
// 页面绘制路径只读 rows，不自己拼文案 —— 每帧拼一次会让「页面静止也不停分配」。
void rebuild_rows(UiState& st);

}  // namespace gui::bright_schedule_host
