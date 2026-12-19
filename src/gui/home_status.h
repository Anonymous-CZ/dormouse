// 主页快捷操作的状态摘要（不 include <windows.h>，可由 test_home_presets / 其它纯逻辑单测
// 独立链接）。
//
// 为什么不直接把 snapshot 丢进页面里数：快捷休眠的倒计时要同时回答「还有几条」和「最早
// 哪条先到」，两者必须来自同一份判据。若按钮按 scheduled 画、撤销却按 action 扫，或倒计时
// 把睡眠/已结束历史一起算进去，就会出现「显示 3 条待休眠却只取消 1 条」这类只在多点几次后
// 才暴露的错位。这里把判据收成一份纯函数，页面只负责展示。
#pragma once

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "scheduler.h"

namespace gui {
namespace home_status {

struct Pending {
  int count = 0;            // 待执行的计划条数
  int64_t remaining_sec = 0;  // 最近一条的剩余秒数（向上取整；无计划为 0）
};

// 汇总尚未执行的休眠计划：只认 action == hibernate 且状态仍为待执行 / 已布防的条目。
// 睡眠 / 唤醒、已执行 / 已取消的历史都不计入 —— 主页的「撤销休眠」只撤销休眠计划，
// 不能因为同页还有一个定时睡眠就把它一并撤掉。
inline Pending pending_hibernate(const std::vector<scheduler::ScheduleOut>& schedules,
                                 int64_t now_ms) {
  Pending out;
  int64_t earliest_due_ms = 0;
  for (const auto& s : schedules) {
    if (s.action != "hibernate") continue;
    if (s.status != "scheduled" && s.status != "armed") continue;
    if (out.count == 0 || s.due_at_ms < earliest_due_ms) earliest_due_ms = s.due_at_ms;
    ++out.count;
  }
  if (out.count > 0) {
    const int64_t remain_ms = earliest_due_ms - now_ms;
    // 向上取整：刚点完 5 分钟应显示 00:05:00 而不是 00:04:59（与 power_countdown 同口径）。
    out.remaining_sec = remain_ms > 0 ? (remain_ms + 999) / 1000 : 0;
  }
  return out;
}

// 快捷休眠标题行右侧的状态文案（与快捷唤醒的「已布防 … 剩余 …」同一形态）。
inline std::string hibernate_status_text(const Pending& pending) {
  if (pending.count <= 0) return "未计划";
  const int64_t seconds = pending.remaining_sec > 0 ? pending.remaining_sec : 0;
  const int h = static_cast<int>(seconds / 3600);
  const int m = static_cast<int>((seconds % 3600) / 60);
  const int s = static_cast<int>(seconds % 60);
  char buf[16];
  std::snprintf(buf, sizeof(buf), "%02d:%02d:%02d", h, m, s);
  return "已计划 " + std::to_string(pending.count) + " 条 · 剩余 " + buf;
}

}  // namespace home_status
}  // namespace gui
