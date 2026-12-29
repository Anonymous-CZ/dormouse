// 单元测试：RTC 唤醒到点 → 调度 tick → 保持清醒窗口 这条端到端链路（真实 waitable timer）。
//
// 为什么需要它：src/wake_keepawake.h 的单测只覆盖状态机（纯逻辑），test_power_win 只覆盖
// 电源层两个调用；中间那段「调度 tick 里怎么判 fired、什么时候起窗口」的粘合代码没有任何
// 断言兜着，而它的两种退化都很难在真机上被发现：
//   - 判定放在「回收到期 RTC 句柄」之后 → 句柄已释放，窗口永不启动（功能等于没做）；
//   - 时长为 0 时仍启动窗口 → 用户关不掉，机器一直不自动睡。
// 这里用真实的 waitable timer（1 秒后到期）在进程内跑完整条链路。
// 还要防止空闲等待吞掉新建 / 恢复计划、结束保持清醒或退出请求，造成计划漏执行或退出卡住。
//
// 不覆盖：真实的「休眠 → RTC 唤醒」循环（需要真机睡眠，命令行见
// `powercfg /lastwake` 与 --debug-keep-awake），以及窗口到期后的 Stop 转换
// （最短窗口是 1 分钟，不适合放进测试套件；Stop 的判定与副作用分别由
// test_wake_keepawake、test_power_win 覆盖）。
#include <chrono>
#include <cstdio>
#include <exception>
#include <future>
#include <stop_token>
#include <thread>

#include "power.h"
#include "scheduler.h"
#include "wake_keepawake.h"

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

void check_scheduler_wait() {
  using namespace std::chrono_literals;
  using scheduler::Action;
  using scheduler::SchedulerApp;
  SchedulerApp app("", "", [](const SchedulerApp::RtcRequest&) { return true; });
  app.tick();
  const auto old = app.create_schedule(Action::Sleep, power::now_epoch_ms() + 60000, "old");
  app.cancel_schedule(old.id);

  std::stop_source stop;
  const auto wait = [&] { return app.wait_for_next_tick(stop.get_token()); };
  const auto woke = [&](std::future<bool>& result) {
    if (result.wait_for(2s) != std::future_status::ready) stop.request_stop();
    return result.get();
  };
  auto next = std::async(std::launch::async, wait);
  CHECK(next.wait_for(650ms) == std::future_status::timeout, "只有历史计划时不再每 500ms 唤醒");
  const auto plan = app.create_schedule(Action::Sleep, power::now_epoch_ms() + 60000, "new");
  CHECK(woke(next), "新建计划唤醒空闲调度线程");
  const auto started = std::chrono::steady_clock::now();
  next = std::async(std::launch::async, wait);
  CHECK(woke(next), "有待执行计划时无需外部通知也能继续检查时间");
  CHECK(std::chrono::steady_clock::now() - started >= 400ms, "存在活动计划时不忙等");
  app.cancel_schedule(plan.id);

  next = std::async(std::launch::async, wait);
  CHECK(next.wait_for(50ms) == std::future_status::timeout, "撤销最后一条计划后回到空闲等待");
  scheduler::Schedule restored;
  restored.id = "s100";
  restored.due_at_ms = power::now_epoch_ms() + 60000;
  app.restore_plans({restored});
  CHECK(woke(next), "恢复待执行计划唤醒空闲调度线程");
  app.cancel_schedule(restored.id);

  app.request_end_keep_awake();
  next = std::async(std::launch::async, wait);
  CHECK(woke(next), "先于等待到达的结束保持清醒请求不丢失");
  app.tick();
  next = std::async(std::launch::async, wait);
  CHECK(next.wait_for(50ms) == std::future_status::timeout, "请求消费后重新等待");
  stop.request_stop();
  CHECK(!next.get() && !wait(), "停止信号在等待期间或等待之前到达均能退出");
}

// 推进调度器最多 max_ms 毫秒（每 50ms 一拍，与 main.cpp 的 500ms 节拍同语义但更快）。
void pump(scheduler::SchedulerApp& app, int max_ms) {
  for (int waited = 0; waited < max_ms; waited += 50) {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    app.tick();
  }
}

}  // namespace

int main() {
  check_scheduler_wait();
  if (g_fail != 0) return 1;
  // 第三个参数是 RTC 唤醒任务的注册 / 注销钩子：这里传空实现 ——
  // 单测**不能**在真机的任务计划程序里留下真的任务（那会在某个时刻把用户的机器叫醒）。
  using RtcRequest = scheduler::SchedulerApp::RtcRequest;
  int disarmed = 0;
  scheduler::SchedulerApp app("", "", [&](const RtcRequest& request) {
    if (request.kind == RtcRequest::Kind::Disarm) ++disarmed;
    return true;
  });

  // ── A：时长为 0（关闭）时，即使 RTC 到点也不得启动窗口 ──
  wake_keepawake::set_default_minutes(0);
  try {
    app.create_schedule(scheduler::Action::Wake, power::now_epoch_ms() + 1000, "test-off");
  } catch (const std::exception& e) {
    std::printf("[SKIP] 无法布防 RTC 唤醒定时器：%s\n", e.what());
    return 0;
  }
  pump(app, 2500);  // 覆盖定时器到期（1s）之后的若干拍
  CHECK(!app.keep_awake_until_ms().has_value(), "时长为 0 时到点也不启动保持清醒");

  // ── B：时长 > 0 时，RTC 到点即启动窗口 ──
  wake_keepawake::set_default_minutes(1);
  try {
    app.create_schedule(scheduler::Action::Wake, power::now_epoch_ms() + 1000, "test-on");
  } catch (const std::exception& e) {
    std::printf("[SKIP] 无法重新布防 RTC 唤醒定时器：%s\n", e.what());
    return 0;
  }

  // 到点前不得启动：多拍的 tick 也不能提前起窗口
  app.tick();
  CHECK(!app.keep_awake_until_ms().has_value(), "RTC 到点前不启动保持清醒");

  bool started = false;
  for (int waited = 0; waited < 3000 && !started; waited += 50) {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    app.tick();
    started = app.keep_awake_until_ms().has_value();
  }
  CHECK(started, "RTC 到点后启动保持清醒（句柄回收之前判定）");

  if (started) {
    const int64_t now = power::now_epoch_ms();
    const int64_t until = *app.keep_awake_until_ms();
    CHECK(until > now, "窗口结束时刻在未来");
    // 起点是「启动那一刻」而不是「定时器到期那一刻」，因此最多比 now 晚 60 秒 + 一拍
    CHECK(until <= now + 62000, "窗口长度约等于配置的 1 分钟");
    // 重复 tick 不得延长窗口（每拍重算结束时刻 = 机器永远不睡）
    pump(app, 500);
    CHECK(app.keep_awake_until_ms().has_value() &&
              *app.keep_awake_until_ms() == until,
          "窗口内重复 tick 不延长结束时刻");
  }

  // ── C：显式休眠前必须能把窗口撤掉 ──
  //
  // 防的症状（2026-12-19 实机）：窗口还剩十几分钟时用户点「立即休眠」，机器根本睡不
  // 去 —— ES_SYSTEM_REQUIRED 挂在调度线程上，UI 线程清不掉它，休眠被系统直接拒绝。
  // 「用户明确要求休眠」必须能撤下这个只该拦「空闲自动」睡眠的窗口。
  if (started) {
    // 撤除要靠**调度线程**落地：ES_SYSTEM_REQUIRED 挂在调度线程上，别的线程清不掉它
    // （生产环境里那是常驻的调度线程；这里另起一个线程跑 tick 来还原同一形状）。
    std::jthread ticker([&app](std::stop_token stop) {
      while (!stop.stop_requested()) {
        app.tick();
        if (!app.wait_for_next_tick(stop)) break;
      }
    });
    const bool cleared = app.end_keep_awake_and_wait(2000);
    ticker.request_stop();
    ticker.join();
    CHECK(cleared, "显式休眠前能撤下保持清醒窗口");
    CHECK(!app.keep_awake_active(), "撤下后窗口不再生效");
    CHECK(!power::keep_awake_requested(), "撤下后内核的保持清醒请求也撤了");
    // 已经没有窗口时再调一次也必须返回成功（幂等）。
    CHECK(app.end_keep_awake_and_wait(200), "窗口本来就不在时撤除是幂等的");
  }

  // 收尾：清除请求（本测试在主线程开，必须在主线程关）+ 撤销唤醒定时器
  power::set_keep_awake(false);
  app.cancel_wake();
  // 最后一条计划撤销后，RTC 注销仍需要下一拍执行，不能直接无限等待。
  std::stop_source stop;
  auto next = std::async(std::launch::async, [&] { return app.wait_for_next_tick(stop.get_token()); });
  if (next.wait_for(std::chrono::seconds(2)) != std::future_status::ready) stop.request_stop();
  CHECK(next.get(), "还有 RTC 任务待注销时继续调度");
  app.tick();
  CHECK(disarmed == 2, "撤销后清理两条 RTC 任务");
  wake_keepawake::set_default_minutes(wake_keepawake::kDefaultMinutes);

  if (g_fail == 0) {
    std::printf("\n全部唤醒后保持清醒端到端测试通过\n");
    return 0;
  }
  std::printf("\n%d 项唤醒后保持清醒端到端测试失败\n", g_fail);
  return 1;
}
