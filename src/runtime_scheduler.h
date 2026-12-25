// 统一后台任务调度器（第一阶段）。
//
// 给从「每模块各自 std::jthread + 条件变量」迁出的后台工作一个共同的最小骨架：
// 一条 worker 线程、事件唤醒的队列、可取消的延迟任务。不碰 UI、不认识 HWND。
//
// 契约（迁移时最容易回归的点）：
//   · start() 可重复调用，不会创建第二条 worker 线程；stop() 可重复调用并阻塞到线程退出。
//   · 只有 start() 成功后 submit / post_after 才接受任务；stop() 开始后一律返回 0（拒收）。
//   · stop() 请求停止时丢弃所有尚未开始的任务（含延迟任务），等当前正在执行的那一个
//     结束再 join。任务体内不得调用 stop()（同一线程 join 自己）。
//   · post_after / post_at 用 steady_clock 的截止时刻排队；worker 用 condition_variable
//     的 wait_until 等到最近一个 deadline，事件唤醒，不轮询空转。
//   · 任务抛出的异常被吞掉，worker 继续服务后续任务 —— 一条坏任务不能带走整个线程。
//   · 任务不得直接操作 UiState：结果只能用 PostMessage 或线程安全队列回 UI 线程
//     （沿用 display_host / metrics_host 等模块的现有约定）。
//
// 用法：
//   runtime_scheduler::Scheduler scheduler;
//   scheduler.start();
//   scheduler.submit([] { ... });
//   scheduler.post_after(std::chrono::seconds(5), [] { ... });
//   scheduler.stop();
#pragma once

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <stop_token>
#include <thread>
#include <utility>
#include <vector>

namespace runtime_scheduler {

using TaskHandle = std::uint64_t;
using Task = std::function<void()>;
using Clock = std::chrono::steady_clock;

class Scheduler {
 public:
  Scheduler() = default;
  ~Scheduler();
  Scheduler(const Scheduler&) = delete;
  Scheduler& operator=(const Scheduler&) = delete;

  // 创建唯一的 worker 线程。已启动时幂等返回 true；线程创建失败返回 false。
  bool start();

  // worker 是否处于运行态（已 start 且尚未 stop 完成）。
  bool running() const;

  // 立即执行的任务（等价于 post_at(Clock::now(), task)）。返回 >0 的句柄；拒收返回 0。
  TaskHandle submit(Task task);

  // 相对 / 绝对截止时刻执行。delay <= 0 等价于 submit。
  TaskHandle post_after(std::chrono::milliseconds delay, Task task);
  TaskHandle post_at(Clock::time_point due, Task task);

  // 取消一个尚未开始执行的任务（含尚未到期的延迟任务）。已经开始执行或已执行完的
  // 不可取消，返回 false。成功取消返回 true。
  bool cancel(TaskHandle handle);

  // 请求停止并 join：拒收新任务，丢弃队列里尚未开始的任务，等正在执行的任务结束。
  // 可重复调用。不得在任务体内调用（同一线程 join 自己）。
  void stop();

  // 等待排队任务全部执行完且没有正在执行的任务，最多等 timeout。
  // 返回 true = 已空闲；false = 超时。
  bool wait_idle(std::chrono::milliseconds timeout);

 private:
  struct Entry {
    TaskHandle handle = 0;
    Clock::time_point due{};
    Task task;
  };

  void worker_main(std::stop_token stop_token);

  // 串行化 start() / stop() 的整体过程（含 join）：不允许并发 stop 还在等待时 start 又看到
  // 旧的 running_ 状态。worker 任务本身不会取这把锁。
  std::mutex lifecycle_mutex_;
  mutable std::mutex mutex_;
  std::condition_variable cv_;
  std::vector<Entry> tasks_;  // 按 due 找最早的一条，未按顺序存放
  std::jthread thread_;
  bool running_ = false;
  bool stopping_ = false;
  bool active_ = false;
  TaskHandle next_handle_ = 1;
};

inline Scheduler::~Scheduler() { stop(); }

inline bool Scheduler::start() {
  std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
  std::lock_guard<std::mutex> lock(mutex_);
  if (running_) return true;
  running_ = true;
  stopping_ = false;
  try {
    thread_ = std::jthread([this](std::stop_token stop_token) { worker_main(stop_token); });
  } catch (...) {
    // 线程创建失败（资源耗尽）：回到未启动态，让调用方可以稍后重试。
    running_ = false;
    return false;
  }
  return true;
}

inline bool Scheduler::running() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return running_;
}

inline TaskHandle Scheduler::post_at(Clock::time_point due, Task task) {
  if (!task) return 0;
  std::lock_guard<std::mutex> lock(mutex_);
  if (!running_ || stopping_) return 0;
  const TaskHandle handle = next_handle_++;
  tasks_.push_back(Entry{handle, due, std::move(task)});
  // 用 notify_all 而不是 notify_one：wait_idle() 与 worker 共用同一个 cv_，
  // notify_one 可能把唯一的唤醒交给 wait_idle 的等待者，worker 反而继续睡着。
  cv_.notify_all();
  return handle;
}

inline TaskHandle Scheduler::post_after(std::chrono::milliseconds delay, Task task) {
  if (delay < std::chrono::milliseconds::zero()) delay = std::chrono::milliseconds::zero();
  return post_at(Clock::now() + delay, std::move(task));
}

inline TaskHandle Scheduler::submit(Task task) {
  return post_at(Clock::now(), std::move(task));
}

inline bool Scheduler::cancel(TaskHandle handle) {
  if (handle == 0) return false;
  std::lock_guard<std::mutex> lock(mutex_);
  for (auto it = tasks_.begin(); it != tasks_.end(); ++it) {
    if (it->handle != handle) continue;
    tasks_.erase(it);
    // 被取消的可能正是 worker 的 wait_until 截止点：叫醒它按新的最近 deadline 重算。
    cv_.notify_all();
    return true;
  }
  return false;
}

inline void Scheduler::stop() {
  std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
  std::jthread worker;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!running_ && !thread_.joinable()) return;
    stopping_ = true;
    if (thread_.joinable()) thread_.request_stop();
    tasks_.clear();
    worker = std::move(thread_);
    cv_.notify_all();
  }
  if (worker.joinable()) worker.join();
  std::lock_guard<std::mutex> lock(mutex_);
  running_ = false;
  stopping_ = false;
  active_ = false;
}

inline bool Scheduler::wait_idle(std::chrono::milliseconds timeout) {
  std::unique_lock<std::mutex> lock(mutex_);
  return cv_.wait_for(lock, timeout, [this] { return tasks_.empty() && !active_; });
}

inline void Scheduler::worker_main(std::stop_token stop_token) {
  for (;;) {
    Task task;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      for (;;) {
        if (stop_token.stop_requested()) return;
        if (tasks_.empty()) {
          cv_.wait(lock, [this, &stop_token] {
            return stop_token.stop_requested() || !tasks_.empty();
          });
          continue;
        }
        const auto next = std::min_element(tasks_.begin(), tasks_.end(),
                                           [](const Entry& a, const Entry& b) {
                                             return a.due < b.due;
                                           });
        if (next->due > Clock::now()) {
          cv_.wait_until(lock, next->due);
          continue;  // 被新任务提前叫醒 / 到了 deadline：回到循环头重新选最早的一条
        }
        task = std::move(next->task);
        tasks_.erase(next);
        active_ = true;
        break;
      }
    }
    try {
      task();
    } catch (...) {
      // 一条任务失败不能带走 worker：继续服务后续任务。
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      active_ = false;
      cv_.notify_all();
    }
  }
}

}  // namespace runtime_scheduler
