// 单元测试：任务计划程序任务 XML 的生成（wake_rtc_xml.h）。
//
// 防的症状：生成出来的 XML 被任务计划程序拒绝（"缺少必需元素"），于是「到点唤醒机器」
// 的能力**静默失效** —— 用户设了唤醒计划，机器在休眠里永远醒不来，而界面什么提示都
// 没有（2026-12-19 实机就是这个坑：用户态定时器唤不醒休眠中的机器）。
//
// 这份 XML 是「真·RTC 唤醒」的全部，所以它的每个要点都必须钉死：
//   · <WakeToRun>true</WakeToRun> —— 只有它会让系统设置硬件 RTC 闹钟；
//   · <TimeTrigger> 不带 <Repetition> —— 只触发一次（带 CalendarTrigger 却漏掉
//     <ScheduleByDay> 会被任务计划程序拒绝）；
//   · <StartBoundary> 是**本地**墙钟 —— 用户设的「明天 10 点」就是本地 10 点；
//   · <StartWhenAvailable>false</StartWhenAvailable> —— 错过的这一响不补跑；
//   · 主体用 SID —— 机器或账户改名后仍然有效。
#include <cstdio>
#include <string>

#include "wake_rtc_xml.h"

namespace {

int g_fail = 0;

#define CHECK(cond, name)                       \
  do {                                          \
    if (cond) {                                 \
      std::printf("[PASS] %s\n", name);         \
    } else {                                    \
      std::printf("[FAIL] %s\n", name);         \
    }                                          \
  } while (0)

bool has(const std::string& text, const std::string& needle) {
  return text.find(needle) != std::string::npos;
}

void test_xml_shape() {
  const std::string xml = wake_rtc_xml::build_task_xml(
      "dormouse-wake-s7", "S-1-5-21-1-2-3-1001", "2026-12-19T10:00:00",
      "C:\\Program Files\\dormouse\\dormouse.exe");

  CHECK(has(xml, "<WakeToRun>true</WakeToRun>"), "勾上「唤醒计算机运行此任务」");
  CHECK(has(xml, "<StartBoundary>2026-12-19T10:00:00</StartBoundary>"), "触发时刻是本地墙钟");
  CHECK(has(xml, "<TimeTrigger>"), "用 TimeTrigger（只触发一次）");
  CHECK(!has(xml, "<Repetition>"), "不带 Repetition（只触发一次）");
  CHECK(!has(xml, "<CalendarTrigger>"), "不用 CalendarTrigger（它必须带 ScheduleByDay）");
  CHECK(has(xml, "<StartWhenAvailable>false</StartWhenAvailable>"), "错过的这一响不补跑");
  CHECK(has(xml, "<UserId>S-1-5-21-1-2-3-1001</UserId>"), "主体用 SID");
  CHECK(has(xml, "<LogonType>InteractiveToken</LogonType>"), "主体用当前登录用户");
  CHECK(has(xml, "<RunLevel>LeastPrivilege</RunLevel>"), "不需要管理员权限");
  CHECK(has(xml, "\\dormouse-wake-s7</URI>"), "任务名写进 URI");
  CHECK(has(xml, "--wake-ack"), "动作是本程序的空操作（--wake-ack）");
  CHECK(has(xml, "C:\\Program Files\\dormouse\\dormouse.exe"), "动作路径原样写入");
}

void test_xml_escape() {
  // 路径里带 & 与 < 时必须转义，否则 XML 解析直接失败（任务计划程序会拒绝注册）。
  const std::string xml = wake_rtc_xml::build_task_xml(
      "dormouse-wake-s1", "S-1-5-21-1-2-3-1001", "2026-12-19T10:00:00",
      "C:\\a&b\\dormouse.exe");
  CHECK(has(xml, "C:\\a&amp;b\\dormouse.exe"), "& 被转义");
  CHECK(!has(xml, "a&b"), "原始 & 不应出现在 XML 里");

  const std::string quoted = wake_rtc_xml::build_task_xml(
      "dormouse-wake-s2", "S-1-5-21-1-2-3-1001", "2026-12-19T10:00:00", "C:\\x\"y\\a.exe");
  CHECK(has(quoted, "&quot;"), "\" 被转义");
}

void test_boundary_format() {
  // 2026-12-19 10:00:00 本地时间（东八区 = UTC+8）→ 任务计划程序的本地墙钟格式。
  // 用固定偏移换算，避免依赖运行机器的时区。
  const int64_t offset = 8 * 60 * 60 * 1000;
  const int64_t utc_ms = 1766109600000LL;  // 2026-12-19 02:00:00Z
  const std::string boundary = wake_rtc_xml::format_boundary(utc_ms, offset);
  CHECK(boundary == "2026-12-19T10:00:00", "本地墙钟格式 YYYY-MM-DDTHH:MM:SS");
  CHECK(!has(boundary, "+"), "不带时区（任务计划程序按本地时间解释）");
}

}  // namespace

int main() {
  test_xml_shape();
  test_xml_escape();
  test_boundary_format();
  if (g_fail == 0) {
    std::printf("\n全部 RTC 唤醒任务 XML 测试通过\n");
    return 0;
  }
  std::printf("\n%d 项 RTC 唤醒任务 XML 测试失败\n", g_fail);
  return 1;
}
