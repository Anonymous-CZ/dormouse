// 单元测试：多唤醒定时器并存 + 重复日程按条续排（真实 waitable timer）。
//
// 为什么需要它：3.10.0 把「全进程只有一个 RTC 定时器槽位」改成多条并存，并把重复日程从
// 全局原子量挪到**每条计划**上。这段粘合（tick 里什么时候补位 / 续排 / 回收句柄、撤销一条
// 会不会误伤别的、恢复时要不要补执行电源动作）没有任何断言兜着，而它的五种退化都不在
// 开发机上立刻暴露：
//   · 续排放在保持清醒判定之前 → 句柄被换掉，「闹钟响过」再也查不到，保持清醒永不启动；
//   · 撤销只撤定时器不清该条的重复标记 → 用户删掉「每天 07:30」，下一拍它又排回来；
//   · 撤销一条把别的定时器一起放掉 → 用户删一条计划，另一条闹钟凭空消失；
//   · 恢复时把已过期的休眠/睡眠计划当待执行 → 重启瞬间机器突然休眠；
//   · 恢复时重建唤醒计划却忘了重新布防 → 计划列表看着正常，到点根本不醒。
// 这里用真实定时器（1 秒后到期）在进程内跑完整条链路。
//
// 不覆盖：真实的「休眠 → RTC 唤醒」循环（需真机睡眠，命令行手法见 README 的
// --debug-keep-awake），以及跨越真实一天/一个周末的续排（由 test_wake_repeat 的
// next_due 单测覆盖）。plans.json 的读写与 7 天剪枝由 test_plan_store 覆盖。
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "power.h"
#include "power_remind.h"
#include "scheduler.h"
#include "timeutil.h"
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

// 推进调度器最多 max_ms 毫秒（每 50ms 一拍，与 main.cpp 的 500ms 节拍同语义但更快）。
void pump(scheduler::SchedulerApp& app, int max_ms) {
  for (int waited = 0; waited < max_ms; waited += 50) {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    app.tick();
  }
}

// 快照里那条「带重复方式的已布防唤醒」。
// 不能只看 wake_info()：它是**最近一条**，本测试里并存的其它定时器随时会把它遮住。
std::optional<scheduler::ScheduleOut> find_repeat_armed(
    const std::vector<scheduler::ScheduleOut>& snap) {
  for (const auto& s : snap) {
    if (s.action == "wake" && s.status == "armed" && s.repeat != "once") return s;
  }
  return std::nullopt;
}

// 等到「续排已经发生」：重复链上出现一条到期时刻比原值晚一小时以上的已布防条目。
bool pump_until_rearmed(scheduler::SchedulerApp& app, int64_t base_due, int max_ms) {
  for (int waited = 0; waited < max_ms; waited += 50) {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    app.tick();
    if (const auto rep = find_repeat_armed(app.snapshot());
        rep.has_value() && rep->due_at_ms > base_due + 3600000) {
      return true;
    }
  }
  return false;
}

// 快照里那条「带重复方式、待执行」的非唤醒计划（休眠 / 睡眠的续排产物）。
// 休眠 / 睡眠没有 RTC 句柄，续排出来的条目状态是 scheduled 而不是 armed。
std::optional<scheduler::ScheduleOut> find_repeat_plan(
    const std::vector<scheduler::ScheduleOut>& snap, const char* action) {
  for (const auto& s : snap) {
    if (s.action == action && s.status == "scheduled" && s.repeat != "once") return s;
  }
  return std::nullopt;
}

int local_minute_of_day(int64_t epoch_ms) {
  const timeutil::Wall w = timeutil::epoch_ms_to_wall(epoch_ms, power::local_offset_ms());
  return static_cast<int>(w.h * 60 + w.mi);
}

int count_status(const std::vector<scheduler::ScheduleOut>& list, const char* status) {
  int n = 0;
  for (const auto& s : list) {
    if (s.status == status) ++n;
  }
  return n;
}

scheduler::Schedule make_plan(const std::string& id, scheduler::Action action, int64_t due,
                              scheduler::Status status) {
  scheduler::Schedule s;
  s.id = id;
  s.action = action;
  s.due_at_ms = due;
  s.created_at_ms = due - 60000;
  s.status = status;
  return s;
}

// 当前快照里的 id 集合。「本拍新冒出来的条目」只能靠它判定：
// 用 created_at_ms 与 due 比较是错的 —— 恢复 / 新建的条目这两个时刻的关系不固定
//（make_plan 就把 created 定在 due - 60s），会把别的计划误判成续排产物。
std::vector<std::string> ids_of(scheduler::SchedulerApp& app) {
  std::vector<std::string> ids;
  for (const auto& s : app.snapshot()) ids.push_back(s.id);
  return ids;
}

bool has_id(const std::vector<std::string>& ids, const std::string& id) {
  return std::find(ids.begin(), ids.end(), id) != ids.end();
}

}  // namespace

int main() {
  // 第三个参数是 RTC 唤醒任务的注册 / 注销钩子：这里传空实现 ——
  // 单测**不能**在真机的任务计划程序里留下真的任务（那会在某个时刻把用户的机器叫醒）。
  scheduler::SchedulerApp app("", "", [](const scheduler::SchedulerApp::RtcRequest&) {
    return true;
  });
  wake_keepawake::set_default_minutes(1);
  // 电源动作干跑：本测试会构造「已过期的休眠计划」，绝不能真的让测试机休眠
  //（--debug-no-suspend 用的是同一个开关）。
  power_remind::set_dry_run(true);

  // ── A：多定时器并存 —— 新建唤醒**不撤销**前一条 ──
  const int64_t now0 = power::now_epoch_ms();
  scheduler::Schedule first;
  scheduler::Schedule second;
  try {
    first = app.create_schedule(scheduler::Action::Wake, now0 + 3600000, "第一条");
    second = app.create_schedule(scheduler::Action::Wake, now0 + 7200000, "第二条");
  } catch (const std::exception& e) {
    std::printf("[SKIP] 无法布防 RTC 唤醒定时器：%s\n", e.what());
    return 0;
  }
  CHECK(app.armed_wake_count() == 2, "两条唤醒计划同时布防（新建不撤销旧布防）");
  {
    const auto nearest = app.wake_info();
    CHECK(nearest.has_value() && nearest->second == first.id, "wake_info 给最近的一条");
    const auto status = app.wake_status();
    CHECK(status.has_value() && status->schedule_id == first.id &&
              status->repeat == wake_repeat::Repeat::Once,
          "wake_status 带出最近一条的重复方式");
  }
  CHECK(app.cancel_schedule(first.id), "按条撤销第一条命中");
  CHECK(app.armed_wake_count() == 1, "撤销一条后另一条仍在布防（不误伤）");
  {
    const auto nearest = app.wake_info();
    CHECK(nearest.has_value() && nearest->second == second.id, "剩下的是第二条");
    CHECK(count_status(app.snapshot(), "cancelled") == 1, "被撤销的条目保留为已取消（历史）");
  }

  // ── B：重复日程打在**新建的那一条**上；到点自动续排，且不吞掉保持清醒（顺序契约） ──
  const int64_t now1 = power::now_epoch_ms();
  const int minute = local_minute_of_day(now1 + 1000);
  const int64_t due1 = now1 + 1000;
  scheduler::Schedule daily;
  try {
    daily = app.create_schedule(scheduler::Action::Wake, due1, "每天唤醒");
  } catch (const std::exception& e) {
    std::printf("[SKIP] 无法重新布防 RTC 唤醒定时器：%s\n", e.what());
    return 0;
  }
  CHECK(app.mark_wake_repeating(daily.id, wake_repeat::Repeat::Daily, minute),
        "重复方式打在新建的那一条上");
  CHECK(app.armed_wake_count() == 2, "重复日程与一次性计划可以并存");
  {
    bool second_still_once = true;
    bool daily_seen = false;
    for (const auto& s : app.snapshot()) {
      if (s.id == second.id && s.repeat != "once") second_still_once = false;
      if (s.id == daily.id) {
        daily_seen = true;
        CHECK(s.repeat == "daily" && s.repeat_minute_of_day == minute,
              "快照里能查到该条的重复方式与定点时刻");
      }
    }
    CHECK(daily_seen, "新建的重复唤醒出现在快照里");
    CHECK(second_still_once, "给一条打重复标记不影响其它计划（重复日程按条持有）");
  }

  const bool rearmed = pump_until_rearmed(app, due1, 5000);
  CHECK(rearmed, "每天：到点后自动续排下一次");
  CHECK(app.keep_awake_until_ms().has_value(),
        "续排不吞掉保持清醒（续排必须在保持清醒判定之后换句柄）");
  if (rearmed) {
    const auto rep = find_repeat_armed(app.snapshot());
    const int64_t now = power::now_epoch_ms();
    CHECK(rep.has_value() && rep->due_at_ms > now + 3600000,
          "续排后到期时刻在未来（不是同一个时刻反复排）");
    CHECK(rep.has_value() && rep->id != daily.id, "续排生成的是新的计划条目");
    CHECK(rep.has_value() && local_minute_of_day(rep->due_at_ms) == minute,
          "每天：续排落在同一钟点（次日的同一分钟）");
    CHECK(rep.has_value() && (rep->due_at_ms - now) > 23 * 3600000 &&
              (rep->due_at_ms - now) < 25 * 3600000,
          "每天：续排约在 24 小时后");
    CHECK(count_status(app.snapshot(), "fired") == 1, "上一响的条目保留为已执行（历史）");
    CHECK(app.armed_wake_count() == 2, "续排只是换句柄，不会多出一条布防");
  }

  // ── C：撤销重复链上的那一条 → 它自己不再续排，且不影响其它定时器 ──
  {
    const auto rep = find_repeat_armed(app.snapshot());
    const std::string rep_id = rep.has_value() ? rep->id : std::string();
    CHECK(app.cancel_schedule(rep_id), "cancel_schedule 命中重复链上的那一条");
    pump(app, 1500);
    CHECK(!find_repeat_armed(app.snapshot()).has_value(),
          "撤销后不再自动续排（不会又冒出一条「每天」）");
    CHECK(app.armed_wake_count() == 1, "撤销一条不影响另一条定时器");
    const auto nearest = app.wake_info();
    CHECK(nearest.has_value() && nearest->second == second.id, "第二条仍处于布防状态");
  }

  // ── D：工作日日程续排必须落在周一至周五 ──
  const int64_t now2 = power::now_epoch_ms();
  const int64_t due2 = now2 + 1000;
  const int weekday_minute = local_minute_of_day(now2 + 1000);
  try {
    const auto weekday = app.create_schedule(scheduler::Action::Wake, due2, "工作日唤醒");
    app.mark_wake_repeating(weekday.id, wake_repeat::Repeat::Weekdays, weekday_minute);
  } catch (const std::exception&) {
    std::printf("[SKIP] 无法布防 RTC 唤醒定时器\n");
    return 0;
  }
  CHECK(pump_until_rearmed(app, due2, 5000), "工作日：到点后自动续排下一次");
  if (const auto rep = find_repeat_armed(app.snapshot()); rep.has_value()) {
    const int wd = wake_repeat::weekday_of(rep->due_at_ms, power::local_offset_ms());
    CHECK(wd >= 1 && wd <= 5, "工作日：续排落在周一至周五（不排在周末）");
    CHECK(local_minute_of_day(rep->due_at_ms) == weekday_minute, "工作日：续排落在同一钟点");
  }

  // ── E：启动恢复（plans.json → restore_plans） ──
  app.cancel_wake();
  CHECK(app.armed_wake_count() == 0, "恢复前没有任何布防");
  const int64_t now3 = power::now_epoch_ms();
  std::vector<scheduler::Schedule> plans;
  // id 故意不用 "s<数字>"：那会与调度器自增序号撞车（撞了的会被重新分配，断言就失效了）
  plans.push_back(make_plan("r1", scheduler::Action::Wake, now3 + 3600000,
                            scheduler::Status::Armed));  // 未来唤醒 → 重新布防
  plans.push_back(make_plan("r2", scheduler::Action::Sleep, now3 + 7200000,
                            scheduler::Status::Scheduled));  // 未来休眠 → 保留待执行
  plans.push_back(make_plan("r3", scheduler::Action::Sleep, now3 - 600000,
                            scheduler::Status::Scheduled));  // 过期休眠 → 只记账，不补执行
  plans.push_back(make_plan("r4", scheduler::Action::Wake, now3 - 3600000,
                            scheduler::Status::Armed));  // 过期唤醒 → 同上
  plans.push_back(make_plan("r5", scheduler::Action::Hibernate, now3 - 7200000,
                            scheduler::Status::Fired));  // 历史 → 原样保留
  plans.push_back(make_plan("r6", scheduler::Action::Wake, now3 + 9000000,
                            scheduler::Status::Armed));  // 第二条未来唤醒 → 同样重新布防
  plans[5].repeat = wake_repeat::Repeat::Daily;
  plans[5].repeat_minute_of_day = 8 * 60;

  const auto res = app.restore_plans(std::move(plans));
  CHECK(res.total == 6, "恢复计数：条目总数");
  CHECK(res.armed == 2, "恢复计数：两条未来唤醒重新布防");
  CHECK(res.arm_failed == 0, "恢复计数：没有布防失败");
  CHECK(res.expired == 2, "恢复计数：两条过期条目记为已执行");
  CHECK(app.armed_wake_count() == 2, "恢复后确实有两条在布防（多定时器并存）");
  {
    int fired = 0, scheduled = 0, armed = 0;
    for (const auto& s : app.snapshot()) {
      if (s.id.empty() || s.id[0] != 'r') continue;  // 只看本次恢复的条目
      if (s.status == "fired") ++fired;
      else if (s.status == "scheduled") ++scheduled;
      else if (s.status == "armed") ++armed;
    }
    CHECK(fired == 3, "恢复后的状态：两条过期 + 一条历史 = 3 条已执行");
    CHECK(scheduled == 1, "恢复后的状态：未来的休眠计划保留待执行");
    CHECK(armed == 2, "恢复后的状态：两条未来唤醒已布防");
  }
  // 过期的休眠计划绝不能被 tick 补执行（本测试开了干跑，但通知队列仍会为「收集到的任务」
  // 记一笔 —— 队列为空正是「第 2) 步一条都没收集到」的证据）。
  app.take_notices();
  pump(app, 600);
  CHECK(app.take_notices().empty(), "恢复后 tick 不补执行任何已过期计划（重启不会突然休眠）");
  CHECK(app.armed_wake_count() == 2, "未来唤醒在若干拍之后仍保持布防");

  // ── F：非唤醒计划（休眠 / 睡眠）的重复续排 ──
  // 到点由 tick 第 2) 步干跑执行（本测试开了 dry_run）并排下一条；全程不申请 RTC 句柄。
  const int64_t now4 = power::now_epoch_ms();
  const int64_t due4 = now4 + 1000;
  const int sleep_minute = local_minute_of_day(due4);
  const auto daily_sleep = app.create_schedule(scheduler::Action::Sleep, due4, "每天睡眠");
  CHECK(app.mark_wake_repeating(daily_sleep.id, wake_repeat::Repeat::Daily, sleep_minute),
        "休眠 / 睡眠计划也能打上重复标记");
  CHECK(app.armed_wake_count() == 2, "休眠计划不占 RTC 句柄（布防数不变）");

  bool plan_advanced = false;
  for (int waited = 0; waited < 5000 && !plan_advanced; waited += 50) {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    app.tick();
    const auto rep = find_repeat_plan(app.snapshot(), "sleep");
    // 续排产物必须是**新条目**（原条目已执行），且到期时刻晚一小时以上
    if (rep.has_value() && rep->id != daily_sleep.id && rep->due_at_ms > due4 + 3600000) {
      plan_advanced = true;
    }
  }
  CHECK(plan_advanced, "每天：休眠 / 睡眠到点执行后自动排下一条");
  CHECK(app.armed_wake_count() == 2, "休眠续排不引入任何 RTC 句柄");
  {
    const auto rep = find_repeat_plan(app.snapshot(), "sleep");
    CHECK(rep.has_value() && local_minute_of_day(rep->due_at_ms) == sleep_minute,
          "每天：休眠 / 睡眠续排落在同一钟点");
    CHECK(rep.has_value() && (rep->due_at_ms - power::now_epoch_ms()) > 23 * 3600000,
          "每天：休眠 / 睡眠续排约在 24 小时后");
    bool fired_seen = false;
    for (const auto& s : app.snapshot()) {
      if (s.id == daily_sleep.id && s.status == "fired") fired_seen = true;
    }
    CHECK(fired_seen, "上一响的休眠条目保留为已执行（历史）");
  }

  // ── G：撤销重复的休眠计划 → 不再续排 ──
  {
    const auto rep = find_repeat_plan(app.snapshot(), "sleep");
    const std::string rep_id = rep.has_value() ? rep->id : std::string();
    CHECK(app.cancel_schedule(rep_id), "cancel_schedule 命中重复的休眠计划");
    pump(app, 1000);
    CHECK(!find_repeat_plan(app.snapshot(), "sleep").has_value(),
          "撤销后不再续排（不会又冒出一条「每天」休眠）");
  }

  // ── H：启动恢复把「错过的重复条目」顺延，而不是记成已执行 ──
  {
    const int64_t now5 = power::now_epoch_ms();
    std::vector<scheduler::Schedule> missed_plans;
    scheduler::Schedule missed =
        make_plan("x1", scheduler::Action::Sleep, now5 - 3600000, scheduler::Status::Scheduled);
    missed.repeat = wake_repeat::Repeat::Daily;
    missed.repeat_minute_of_day = 8 * 60;
    missed_plans.push_back(missed);
    const auto res2 = app.restore_plans(std::move(missed_plans));
    CHECK(res2.rearmed == 1, "恢复计数：过期的重复条目被顺延");
    CHECK(res2.expired == 0, "恢复计数：顺延的条目不记已执行");
    const auto rep = find_repeat_plan(app.snapshot(), "sleep");
    CHECK(rep.has_value(), "顺延后该条回到待执行");
    if (rep.has_value()) {
      CHECK(rep->due_at_ms > now5, "顺延后到期时刻在未来");
      CHECK(local_minute_of_day(rep->due_at_ms) == 8 * 60, "顺延落在同一定点时刻");
    }
    // 顺延出来的条目同样不得被 tick 立刻补执行（错过的这一响就是错过了）
    app.take_notices();
    pump(app, 600);
    CHECK(app.take_notices().empty(), "顺延的重复条目不会被补执行（重启不会突然休眠）");
  }

  // ── I：限定次数（remaining）用尽后收链 —— 最后一条照常响，响完不再续排 ──
  // 这是 3.14.0「重复次数」的核心契约：判据只在 next_spec_after_fire 一处，
  // 收链必须同时清重复语义 + 释放 RTC 句柄（否则会留下一条「每天」的已执行记录 + 一个
  // 再也无人释放的句柄）。
  {
    const int armed_before = app.armed_wake_count();
    const int64_t now6 = power::now_epoch_ms();
    const int64_t due6 = now6 + 1000;
    const int limit_minute = local_minute_of_day(due6);
    scheduler::Schedule limited;
    try {
      limited = app.create_schedule(scheduler::Action::Wake, due6, "限 1 次");
    } catch (const std::exception&) {
      std::printf("[SKIP] 无法布防 RTC 唤醒定时器\n");
      return 0;
    }
    wake_repeat::Spec spec;
    spec.mode = wake_repeat::Repeat::Daily;
    spec.minute_of_day = limit_minute;
    spec.remaining = 1;
    CHECK(app.mark_wake_repeating(limited.id, spec), "次数限定打在新建的那一条上");
    CHECK(app.armed_wake_count() == armed_before + 1, "限次数的唤醒照常布防");
    const std::vector<std::string> before = ids_of(app);

    bool fired = false;
    for (int waited = 0; waited < 5000 && !fired; waited += 50) {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      app.tick();
      for (const auto& s : app.snapshot()) {
        if (s.id == limited.id && s.status == "fired") fired = true;
      }
    }
    CHECK(fired, "限 1 次的唤醒仍会响一次（不是被跳过）");
    bool cleared = false;
    int new_rows = 0;
    for (const auto& s : app.snapshot()) {
      if (s.id == limited.id) cleared = (s.repeat == "once" && s.repeat_remaining == 0);
      if (!has_id(before, s.id)) ++new_rows;  // 只有「新冒出来的条目」才是续排产物
    }
    CHECK(cleared, "收链后该条的重复语义清回一次性（列表里不再显示「每天」）");
    CHECK(new_rows == 0, "次数用尽后不再自动续排（没有新条目冒出来）");
    CHECK(app.armed_wake_count() == armed_before, "收链把 RTC 句柄也交还了（布防数回落）");
  }

  // ── J：次数递减要落在**续排出来的那一条**上（不是只改内存里的旧值） ──
  // 递减写错地方的表现：第一次响完之后快照里仍是「剩余 3 次」，用户以为还能响 3 次。
  {
    const int64_t now7 = power::now_epoch_ms();
    const int64_t due7 = now7 + 1000;
    const int limited_minute = local_minute_of_day(due7);
    const auto limited_sleep = app.create_schedule(scheduler::Action::Sleep, due7, "限 3 次");
    wake_repeat::Spec spec;
    spec.mode = wake_repeat::Repeat::Daily;
    spec.minute_of_day = limited_minute;
    spec.remaining = 3;
    CHECK(app.mark_wake_repeating(limited_sleep.id, spec), "休眠计划也能带剩余次数");
    const std::vector<std::string> before = ids_of(app);

    bool advanced = false;
    for (int waited = 0; waited < 5000 && !advanced; waited += 50) {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      app.tick();
      for (const auto& s : app.snapshot()) {
        if (s.action == "sleep" && s.status == "scheduled" && !has_id(before, s.id)) {
          advanced = true;
        }
      }
    }
    CHECK(advanced, "限 3 次：第一次执行后照常排下一条");
    bool product_ok = false;
    bool origin_fired = false;
    int products = 0;
    for (const auto& s : app.snapshot()) {
      if (s.action == "sleep" && s.status == "scheduled" && !has_id(before, s.id)) {
        ++products;
        product_ok = (s.repeat == "daily" && s.repeat_remaining == 2);
        CHECK(local_minute_of_day(s.due_at_ms) == limited_minute,
              "限 3 次：续排仍落在同一钟点");
      }
      if (s.id == limited_sleep.id) origin_fired = (s.status == "fired");
    }
    CHECK(products == 1, "只排出一条续排产物");
    CHECK(product_ok, "续排产物带出递减后的剩余次数（3 → 2）");
    CHECK(origin_fired, "上一响的休眠条目收成已执行");
  }

  // 收尾：清除保持清醒请求（本测试在主线程开，必须在主线程关）+ 撤销唤醒定时器
  power::set_keep_awake(false);
  app.cancel_wake();
  power_remind::set_dry_run(false);
  wake_keepawake::set_default_minutes(wake_keepawake::kDefaultMinutes);

  if (g_fail == 0) {
    std::printf("\n全部重复日程 / 多定时器调度测试通过\n");
    return 0;
  }
  std::printf("\n%d 项重复日程 / 多定时器调度测试失败\n", g_fail);
  return 1;
}
