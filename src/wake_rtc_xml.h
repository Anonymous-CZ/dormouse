// 任务计划程序（Task Scheduler）任务 XML 的生成（纯逻辑：只拼字符串，不碰注册表 /
// 任务计划程序，可被 test_wake_rtc_xml 独立链接）。
//
// 这份 XML 是「真·RTC 唤醒」的全部：Windows 只会为**勾了「唤醒计算机运行此任务」**
// （<WakeToRun>true</WakeToRun>）的任务设置硬件 RTC 闹钟，而只有 RTC 闹钟能把机器
// 从**休眠（S4）**里叫回来。用户态 waitable timer 做不到这件事（见 wake_outcome.h）。
//
// 格式细节（都在实机上验过）：
//   · <TimeTrigger> 不带 <Repetition> 才是「只触发一次」；<CalendarTrigger> 必须带
//     <ScheduleByDay>，否则任务计划程序报「缺少必需元素」而拒绝注册；
//   · <StartBoundary> 不带时区时按**本地时间**解释 —— 我们要的正是本地墙钟；
//   · 主体用 **SID**（不是「域\用户名」）：机器或账户改名后 SID 不变，任务主体不会失效；
//   · <StartWhenAvailable>false</StartWhenAvailable>：错过的这一响**不补跑**（补跑会在
//     机器刚醒来时弹一个不该有的窗口），到点没响就是没响。
#pragma once

#include <cstdint>
#include <cstdio>
#include <string>

#include "timeutil.h"

namespace wake_rtc_xml {

// XML 文本转义（任务名 / 路径里可能带 & < > " '）。
inline std::string escape(const std::string& text) {
  std::string out;
  out.reserve(text.size());
  for (const char c : text) {
    switch (c) {
      case '&': out += "&amp;"; break;
      case '<': out += "&lt;"; break;
      case '>': out += "&gt;"; break;
      case '"': out += "&quot;"; break;
      case '\'': out += "&apos;"; break;
      default: out.push_back(c); break;
    }
  }
  return out;
}

// 本地墙钟 → 任务计划程序的触发时刻 "2026-12-19T10:00:00"。
// 不带时区：任务计划程序按本地时间解释，正是我们要的（用户设的「明天 10 点」就是本地 10 点）。
inline std::string format_boundary(int64_t epoch_ms, int64_t offset_ms) {
  const timeutil::Wall w = timeutil::epoch_ms_to_wall(epoch_ms, offset_ms);
  char buf[32] = {0};
  std::snprintf(buf, sizeof(buf), "%04lld-%02lld-%02lldT%02lld:%02lld:%02lld",
                static_cast<long long>(w.y), static_cast<long long>(w.mo),
                static_cast<long long>(w.d), static_cast<long long>(w.h),
                static_cast<long long>(w.mi), static_cast<long long>(w.s));
  return buf;
}

// 生成「到点把机器叫醒」的任务 XML。
//
// task_name：任务名（不含反斜杠；注册时补成根目录下的名字）。
// user_sid ：任务主体（当前用户的 SID）。
// boundary_local：触发时刻（本地墙钟，"2026-12-19T10:00:00"）。
// command   ：到点后执行的程序（本程序自身，带 --wake-ack 立刻退出；见 main.cpp）。
inline std::string build_task_xml(const std::string& task_name, const std::string& user_sid,
                                  const std::string& boundary_local, const std::string& command) {
  std::string xml;
  xml += "<?xml version=\"1.0\" encoding=\"UTF-16\"?>\r\n";
  xml += "<Task version=\"1.2\" xmlns=\"http://schemas.microsoft.com/windows/2004/02/mit/task\">\r\n";
  xml += "  <RegistrationInfo>\r\n";
  xml += "    <URI>\\" + escape(task_name) + "</URI>\r\n";
  xml += "  </RegistrationInfo>\r\n";
  xml += "  <Triggers>\r\n";
  xml += "    <TimeTrigger>\r\n";
  xml += "      <StartBoundary>" + escape(boundary_local) + "</StartBoundary>\r\n";
  xml += "      <Enabled>true</Enabled>\r\n";
  xml += "    </TimeTrigger>\r\n";
  xml += "  </Triggers>\r\n";
  xml += "  <Principals>\r\n";
  xml += "    <Principal id=\"Author\">\r\n";
  xml += "      <UserId>" + escape(user_sid) + "</UserId>\r\n";
  xml += "      <LogonType>InteractiveToken</LogonType>\r\n";
  xml += "      <RunLevel>LeastPrivilege</RunLevel>\r\n";
  xml += "    </Principal>\r\n";
  xml += "  </Principals>\r\n";
  xml += "  <Settings>\r\n";
  xml += "    <DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>\r\n";
  xml += "    <StopIfGoingOnBatteries>false</StopIfGoingOnBatteries>\r\n";
  xml += "    <WakeToRun>true</WakeToRun>\r\n";
  xml += "    <Enabled>true</Enabled>\r\n";
  xml += "    <StartWhenAvailable>false</StartWhenAvailable>\r\n";
  xml += "    <ExecutionTimeLimit>PT1M</ExecutionTimeLimit>\r\n";
  xml += "    <MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy>\r\n";
  xml += "  </Settings>\r\n";
  xml += "  <Actions Context=\"Author\">\r\n";
  xml += "    <Exec>\r\n";
  xml += "      <Command>" + escape(command) + "</Command>\r\n";
  xml += "      <Arguments>--wake-ack</Arguments>\r\n";
  xml += "    </Exec>\r\n";
  xml += "  </Actions>\r\n";
  xml += "</Task>\r\n";
  return xml;
}

}  // namespace wake_rtc_xml
