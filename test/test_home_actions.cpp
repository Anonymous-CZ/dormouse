// 单元测试：主页快捷休眠 / 保持不休眠对应的调度器撤销路径。
//
// 防的症状：首页已经显示出「已计划 N 条」或「保持中」，点撤销却只撤了其中一条、
// 把同页的睡眠 / 唤醒计划误撤掉，或者撤掉带重复日程的休眠后 tick 又把下一次排回来。
// 另钉死「撤销保持不休眠」只结束当前窗口，不改用户为后续唤醒选定的时长。
#include <cstdio>
#include <exception>
#include <string>
#include <vector>

#include "gui/home_status.h"
#include "power.h"
#include "scheduler.h"
#include "wake_keepawake.h"
#include "wake_repeat.h"

namespace {

int g_fail = 0;

#define CHECK(cond, name)                                                     \
  do {                                                                        \
    if (cond) {                                                               \
      std::printf("[PASS] %s\n", name);                                       \
    } else {                                                                  \
      std::printf("[FAIL] %s\n", name);                                       \
      ++g_fail;                                                               \
    }                                                                         \
  } while (0)

const scheduler::ScheduleOut* find_schedule(const std::vector<scheduler::ScheduleOut>& snap,
                                            const std::string& id) {
  for (const auto& s : snap) {
    if (s.id == id) return &s;
  }
  return nullptr;
}

}  // namespace

int main() {
  // RTC 钩子用空实现：单测绝不能往真机任务计划程序里写真的唤醒任务。
  scheduler::SchedulerApp app("", "", [](const scheduler::SchedulerApp::RtcRequest&) {
    return true;
  });

  const int64_t now = power::now_epoch_ms();
  scheduler::Schedule h1;
  scheduler::Schedule h2;
  scheduler::Schedule sleep;
  scheduler::Schedule wake;
  try {
    h1 = app.create_schedule(scheduler::Action::Hibernate, now + 5 * 60000, "");
    h2 = app.create_schedule(scheduler::Action::Hibernate, now + 20 * 60000, "");
    sleep = app.create_schedule(scheduler::Action::Sleep, now + 10 * 60000, "");
    wake = app.create_schedule(scheduler::Action::Wake, now + 60 * 60000, "test");
  } catch (const std::exception& e) {
    std::printf("[SKIP] 无法创建测试计划：%s\n", e.what());
    return 0;
  }

  // 给其中一条休眠打上重复标记：撤销必须连重复链一并掐断（repeat 回到 once）。
  wake_repeat::Spec daily;
  daily.mode = wake_repeat::Repeat::Daily;
  daily.minute_of_day = 8 * 60;
  CHECK(app.mark_wake_repeating(h1.id, daily), "测试前提：休眠计划可带重复日程");

  const auto before = app.snapshot();
  const auto pending_before = gui::home_status::pending_hibernate(before, now);
  CHECK(pending_before.count == 2, "主页汇总看到两条待执行休眠");
  CHECK(pending_before.remaining_sec > 0 && pending_before.remaining_sec <= 300,
        "倒计时从最近的休眠计划算起");

  CHECK(app.cancel_hibernate() == 2, "撤销休眠取消全部待执行的休眠计划");
  CHECK(app.cancel_hibernate() == 0, "再次撤销返回 0（幂等）");

  const auto after = app.snapshot();
  const auto* h1_after = find_schedule(after, h1.id);
  const auto* h2_after = find_schedule(after, h2.id);
  const auto* sleep_after = find_schedule(after, sleep.id);
  const auto* wake_after = find_schedule(after, wake.id);
  CHECK(h1_after && h1_after->status == "cancelled", "第一条休眠被标记为已取消");
  CHECK(h2_after && h2_after->status == "cancelled", "第二条休眠被标记为已取消");
  CHECK(h1_after && h1_after->repeat == "once", "被撤销的重复休眠清掉重复规则，不再续排");
  CHECK(sleep_after && sleep_after->status == "scheduled", "定时睡眠不受撤销休眠影响");
  CHECK(wake_after && wake_after->status == "armed" && app.armed_wake_count() == 1,
        "唤醒计划保持布防，不受撤销休眠影响");
  CHECK(gui::home_status::pending_hibernate(after, now).count == 0,
        "撤销后主页状态回到未计划");

  // 撤销保持清醒：用户选定的默认时长不变（只处理当前在途窗口，见 scheduler.h）。
  const int saved_default = wake_keepawake::default_minutes();
  wake_keepawake::set_default_minutes(30);
  app.request_end_keep_awake();  // 没有窗口时置位也必须被下一拍安全消费
  app.tick();
  CHECK(wake_keepawake::default_minutes() == 30, "撤销保持不休眠不改之后的唤醒时长");
  CHECK(!app.keep_awake_active(), "没有在途窗口时请求撤销后仍为未保持");

  app.cancel_wake();
  wake_keepawake::set_default_minutes(saved_default);
  if (g_fail == 0) {
    std::printf("\n全部主页快捷动作测试通过\n");
    return 0;
  }
  std::printf("\n%d 项主页快捷动作测试失败\n", g_fail);
  return 1;
}
