// 软件联动采样线程：只有启用进程触发时才启动，同一线程复用所有采样请求。
// UI 只提交配置快照、取走结果。没有目标时 stop() 回收线程，禁止每秒 std::async 起线程。
// 一次只允许一份在途请求 / 未消费结果，避免旧采样堆积和退出时继续发布结果。
// 不依赖 windows.h，采样器可注入，测试能验证线程复用、背压和停止语义。
#pragma once

#include <condition_variable>
#include <functional>
#include <mutex>
#include <string>
#include <stop_token>
#include <thread>
#include <utility>
#include <vector>

#include "program_store.h"

namespace gui::process_probe {

struct Observation {
  std::string program_id;
  int64_t config_revision = 0;
  bool alive = false;
};

class Worker {
 public:
  using Profiles = std::vector<program_store::ProgramProfile>;
  using Observations = std::vector<Observation>;
  using Sampler = std::function<Observations(const Profiles&)>;

  explicit Worker(Sampler sampler) : sampler_(std::move(sampler)) {}
  ~Worker() { stop(); }

  bool submit(Profiles profiles) {
    if (profiles.empty()) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    if (busy_ || ready_ || stopping_) return false;
    if (!thread_.joinable()) thread_ = std::jthread([this](std::stop_token token) { run(token); });
    profiles_ = std::move(profiles);
    busy_ = pending_ = true;
    cv_.notify_one();
    return true;
  }

  bool take(Observations& out) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!ready_) return false;
    out = std::move(result_);
    ready_ = false;
    return true;
  }

  // 由 UI 生命周期调用，不能与 submit/stop 并发；正在枚举的快照完成后退出。
  void stop() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      stopping_ = true;
      if (thread_.joinable()) thread_.request_stop();
    }
    cv_.notify_one();
    if (thread_.joinable()) thread_.join();
    std::lock_guard<std::mutex> lock(mutex_);
    profiles_.clear();
    result_.clear();
    stopping_ = busy_ = pending_ = ready_ = false;
  }

 private:
  void run(std::stop_token stop_token) {
    for (;;) {
      Profiles profiles;
      {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait(lock, [this, &stop_token] { return stopping_ || stop_token.stop_requested() || pending_; });
        if (stopping_ || stop_token.stop_requested()) return;
        profiles = std::move(profiles_);
        pending_ = false;
      }
      Observations result;
      try { result = sampler_(profiles); } catch (...) { /* 读取失败不合成退出边沿。 */ }
      std::lock_guard<std::mutex> lock(mutex_);
      if (stopping_ || stop_token.stop_requested()) return;
      result_ = std::move(result);
      ready_ = true;
      busy_ = false;
    }
  }

  Sampler sampler_;
  std::mutex mutex_;
  std::condition_variable cv_;
  std::jthread thread_;
  Profiles profiles_;
  Observations result_;
  bool busy_ = false;
  bool pending_ = false;
  bool ready_ = false;
  bool stopping_ = false;
};

}  // namespace gui::process_probe
