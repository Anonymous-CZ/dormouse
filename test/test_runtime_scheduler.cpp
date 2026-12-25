// runtime_scheduler 统一 worker 调度器生命周期单测。
//
// 钉死的症状：重复 start 会起第二条线程（同一任务跑两遍 / 乱序）；post_after 提前或永不
// 执行；cancel 无效（已取消的延迟任务仍会醒来碰已释放的窗口）；stop 被 1 小时后的延迟
// 任务拖住、或不等待正在执行的任务（退出卡死 / 释放后使用）；任务抛异常带走 worker
// （后面的任务永远不跑）；stop 后还能 submit（已停的线程被重新拉起来）。
#include "runtime_scheduler.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <latch>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace runtime_scheduler;
using namespace std::chrono;

namespace {
int g_fail = 0;
#define CHECK(cond, name) do { if (!(cond)) { std::printf("FAIL: %s\n", name); ++g_fail; } } while (0)
}  // namespace

int main() {
  // 基本生命周期：重复 start 只一条线程；全部任务在同一个 worker 线程上各跑一次；
  // stop 拒收新任务并允许重新 start。
  {
    Scheduler s;
    CHECK(s.submit([] {}) == 0, "submit before start is rejected");
    CHECK(s.start(), "start returns true");
    CHECK(s.start(), "start is idempotent");
    std::atomic<int> hits{0};
    std::mutex ids_mu;
    std::vector<std::thread::id> ids;
    for (int i = 0; i < 6; ++i) {
      CHECK(s.submit([&] {
        hits.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard<std::mutex> lock(ids_mu);
        ids.push_back(std::this_thread::get_id());
      }) != 0, "submit returns a handle");
    }
    CHECK(s.wait_idle(milliseconds(2000)), "wait_idle sees all tasks finish");
    CHECK(hits.load() == 6, "each submitted task runs exactly once");
    bool same_worker = false;
    bool not_caller = false;
    {
      std::lock_guard<std::mutex> lock(ids_mu);
      same_worker = !ids.empty();
      for (const auto id : ids) same_worker = same_worker && id == ids.front();
      not_caller = !ids.empty() && ids.front() != std::this_thread::get_id();
    }
    CHECK(same_worker, "all tasks run on one worker thread");
    CHECK(not_caller, "worker thread is not the caller thread");
    s.stop();
    CHECK(!s.running(), "running is false after stop");
    CHECK(s.submit([] {}) == 0, "submit after stop is rejected");
    CHECK(s.start(), "scheduler can restart after stop");
    std::atomic<int> again{0};
    CHECK(s.submit([&] { again.fetch_add(1); }) != 0, "submit after restart accepted");
    CHECK(s.wait_idle(milliseconds(2000)) && again.load() == 1, "restarted scheduler runs tasks");
    s.stop();
    s.stop();  // 幂等
  }

  // 截止时间：20ms 的任务先于 150ms 的任务执行，且不会在 deadline 前提前跑。
  {
    Scheduler s;
    CHECK(s.start(), "deadline scenario start");
    std::mutex order_mu;
    std::vector<int> order;
    s.post_after(milliseconds(150), [&] {
      std::lock_guard<std::mutex> lock(order_mu);
      order.push_back(1);
    });
    s.post_after(milliseconds(20), [&] {
      std::lock_guard<std::mutex> lock(order_mu);
      order.push_back(2);
    });
    const auto began = steady_clock::now();
    CHECK(s.wait_idle(milliseconds(2000)), "delayed tasks complete");
    const auto elapsed = steady_clock::now() - began;
    CHECK(elapsed >= milliseconds(120), "delayed task does not run before its deadline");
    bool ordered = false;
    {
      std::lock_guard<std::mutex> lock(order_mu);
      ordered = order.size() == 2 && order[0] == 2 && order[1] == 1;
    }
    CHECK(ordered, "earliest deadline runs first");
    s.stop();
  }

  // 取消：执行中的任务占住 worker 时，队列里（及未来的延迟）任务可被 cancel 且永不执行。
  {
    Scheduler s;
    CHECK(s.start(), "cancel scenario start");
    std::latch entered(1);
    std::latch gate(1);
    CHECK(s.submit([&] {
      entered.count_down();
      gate.wait();
    }) != 0, "blocking task submitted");
    entered.wait();
    std::atomic<int> ran{0};
    const auto handle = s.submit([&] { ran.fetch_add(1); });
    CHECK(handle != 0, "queued task has handle");
    CHECK(s.cancel(handle), "cancel removes queued task");
    CHECK(!s.cancel(handle), "cancel twice is false");
    CHECK(!s.cancel(999999), "cancel unknown handle is false");
    const auto delayed = s.post_after(milliseconds(100), [&] { ran.fetch_add(1); });
    CHECK(delayed != 0, "delayed task has handle");
    CHECK(s.cancel(delayed), "cancel removes delayed task");
    gate.count_down();
    CHECK(s.wait_idle(milliseconds(2000)), "idle after blocking task");
    std::this_thread::sleep_for(milliseconds(150));
    CHECK(ran.load() == 0, "cancelled tasks never run");
    s.stop();
  }

  // stop：等正在执行的任务结束后 join，而不是等 1 小时后的延迟任务；延迟任务被丢弃；
  // 停止后 submit 被拒。
  {
    Scheduler s;
    CHECK(s.start(), "stop scenario start");
    std::latch entered(1);
    std::latch gate(1);
    CHECK(s.submit([&] {
      entered.count_down();
      gate.wait();
    }) != 0, "blocking task submitted");
    entered.wait();
    std::atomic<int> delayed{0};
    CHECK(s.post_after(hours(1), [&] { delayed.fetch_add(1); }) != 0,
          "far-future delayed task accepted");
    std::atomic<bool> stop_done{false};
    std::thread stopper([&] {
      s.stop();
      stop_done.store(true);
    });
    std::this_thread::sleep_for(milliseconds(30));
    CHECK(!stop_done.load(), "stop waits for the in-flight task");
    gate.count_down();
    stopper.join();
    CHECK(stop_done.load(), "stop returns after the in-flight task completes");
    CHECK(delayed.load() == 0, "stop drops a far-future delayed task");
    CHECK(s.submit([] {}) == 0, "stopped scheduler rejects new tasks");
    s.stop();
  }

  // 任务抛异常不能带走 worker：后续任务仍要执行。
  {
    Scheduler s;
    CHECK(s.start(), "exception scenario start");
    std::atomic<int> after{0};
    s.submit([] { throw std::runtime_error("boom"); });
    s.submit([&] { after.fetch_add(1); });
    CHECK(s.wait_idle(milliseconds(2000)), "wait_idle after throwing task");
    CHECK(after.load() == 1, "worker survives a throwing task");
    s.stop();
  }

  // wait_idle 与 worker 共用一个 condition_variable：notify_one 可能把唤醒交给
  // wait_idle 的等待者，worker 反而继续睡 —— 任务永远轮不到。多个 wait_idle 等待者
  // 同时在场时也必须把 worker 叫醒。
  {
    Scheduler s;
    CHECK(s.start(), "wait_idle contention start");
    std::atomic<bool> stop_waiters{false};
    std::vector<std::thread> waiters;
    for (int i = 0; i < 4; ++i) {
      waiters.emplace_back([&] {
        while (!stop_waiters.load(std::memory_order_relaxed)) {
          s.wait_idle(milliseconds(20));
        }
      });
    }
    std::this_thread::sleep_for(milliseconds(30));
    std::atomic<int> done{0};
    bool all_ok = true;
    for (int round = 0; round < 20; ++round) {
      s.submit([&] { done.fetch_add(1); });
      const auto deadline = steady_clock::now() + milliseconds(500);
      while (done.load() < round + 1 && steady_clock::now() < deadline) {
        std::this_thread::sleep_for(milliseconds(1));
      }
      if (done.load() < round + 1) {
        all_ok = false;
        break;
      }
    }
    CHECK(all_ok, "wait_idle waiters cannot steal the worker wakeup");
    stop_waiters.store(true);
    for (auto& waiter : waiters) waiter.join();
    s.stop();
  }

  return g_fail != 0;
}
