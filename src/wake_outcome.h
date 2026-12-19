// 唤醒结果判定（纯逻辑：不碰 windows.h / 电源 / 调度器，可被 test_wake_outcome 独立链接）。
//
// 为什么必须有这一层：**「闹钟响过」不等于「机器真的按时醒过来了」**。
// 用户态 waitable timer（SetWaitableTimer + fResume）只能把机器从**睡眠（S3）**唤醒；
// 休眠（S4）等于关机，只有硬件 RTC 闹钟能叫醒它，而 Windows 只为勾了「唤醒计算机运行
// 此任务」的任务计划程序任务设置 RTC 闹钟。于是在休眠状态下：
//   · 到点时定时器照样「响」（内核计时器照常到点）；
//   · 但机器还在睡，什么也没发生；
//   · 计划却因此被记成「已执行」—— 用户看到的就是「显示执行成功，机器却没醒」。
//
// 判据只有两条，缺一不可：
//   · 到期那一刻进程是不是被冻结了（冻结 = 机器睡着，用户态定时器到点也没用）；
//   · 机器真正醒来的时刻（进程恢复后第一次 tick 的时刻）比到期时刻晚多少。
#pragma once

#include <cstdint>

namespace wake_outcome {

enum class Result {
  Fired,  // 到点即醒（或到点时机器本来就醒着）—— 算成功
  Late,   // 到点时机器在睡，醒来时已经晚了 —— 必须如实报「未按时唤醒」
};

// 判定容差：硬件 RTC 闹钟通常只有分钟级精度，差几分钟仍算按时唤醒。
inline constexpr int64_t kDefaultGraceMs = 3 * 60 * 1000;

// frozen_at_due：到期那一刻进程被冻结（机器在睡）。
// now_ms：进程恢复后第一次 tick 的时刻（≈ 机器真正醒来的时刻）。
inline Result judge(bool frozen_at_due, int64_t due_at_ms, int64_t now_ms, int64_t grace_ms) {
  if (!frozen_at_due) return Result::Fired;  // 到点时机器醒着：定时器正常触发，算成功
  const int64_t late = now_ms - due_at_ms;
  if (late <= grace_ms) return Result::Fired;  // 按时醒来（RTC 闹钟有分钟级误差）
  return Result::Late;
}

// 迟到的毫秒数（给文案用；没迟到时返回 0）。
inline int64_t late_ms(bool frozen_at_due, int64_t due_at_ms, int64_t now_ms) {
  if (!frozen_at_due) return 0;
  const int64_t late = now_ms - due_at_ms;
  return late > 0 ? late : 0;
}

}  // namespace wake_outcome
