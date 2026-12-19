// 真·RTC 唤醒：借任务计划程序（Task Scheduler）的「唤醒计算机运行此任务」设置硬件
// RTC 闹钟，把机器从**休眠（S4）**里叫回来。
//
// 为什么用户态定时器不够：scheduling 里的 wake 计划用的是用户态 waitable timer
//（SetWaitableTimer + fResume，见 power.cpp），它只能把机器从**睡眠（S3）**唤醒；
// 休眠等于关机 —— 固件只认硬件 RTC 闹钟，而 Windows 只为勾了「唤醒计算机运行此任务」
// 的任务计划程序任务设置那个闹钟。实测（本机 2026-12-19）：机器带着唤醒计划进入休眠，
// 到点时用户态定时器照样「响」，机器却一直睡到用户手动唤醒 —— 计划却被记成「已执行」。
//
// 这里的任务动作是本程序自身的 `--wake-ack`（立刻退出的空操作，见 main.cpp）：
// 闹钟真正起作用的是「任务存在且勾了 WakeToRun」这件事本身，任务动作只是为了让它
// 有一个合法、无声、不会弹窗的目标。
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace wake_rtc {

// 任务名前缀（cleanup_stale 靠它认出「本程序留下的任务」）。
extern const char* const kTaskPrefix;

// 计划 id → 任务名。
std::string task_name(const std::string& schedule_id);

// 注册「到点把机器叫醒」的任务。成功返回 true；失败返回 false（error 携带原因）——
// 调用方退回用户态定时器即可（睡眠场景仍然能唤醒）。
// local_offset_ms：本地时区偏移（本地 = UTC + offset），用来把到期时刻写成本地墙钟。
bool arm(const std::string& schedule_id, int64_t due_epoch_ms, int64_t local_offset_ms,
         std::string& error);

// 注销（计划取消 / 已执行 / 启动时清理残留）。任务不存在也算成功。
void disarm(const std::string& schedule_id);

// 清理本程序留下、但已不对应任何在册计划的任务（进程被强杀等残留）。
// live_ids 为当前仍然有效的计划 id。返回删除的条数。
int cleanup_stale(const std::vector<std::string>& live_ids);

}  // namespace wake_rtc
