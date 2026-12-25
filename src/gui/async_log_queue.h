// 热键诊断的有界异步写入器。回调只尝试入队，不能等文件锁 / 磁盘 / 满队列。
// 满、队列锁忙、未启动时丢弃诊断；stop 拒收新记录并排空已接收记录。
// Sink 在独立线程上执行且不持队列锁，慢写盘不能拖住系统输入。
// 不依赖 Win32，可注入阻塞 Sink 验证背压与关闭时的排空语义。
#pragma once

#include <array>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <mutex>
#include <string>
#include <stop_token>
#include <thread>
#include <utility>

namespace gui::debug_log {

class AsyncWriter {
 public:
  using Sink = std::function<void(const std::wstring&, const std::string&)>;
  static constexpr std::size_t kCapacity = 128;

  explicit AsyncWriter(Sink sink) : sink_(std::move(sink)) {}
  ~AsyncWriter() { stop(); }

  bool start() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (thread_.joinable()) return true;
    stopping_ = false;
    accepting_ = true;
    try { thread_ = std::jthread([this](std::stop_token token) { run(token); }); }
    catch (...) { accepting_ = false; return false; }
    return true;
  }

  bool try_append(const wchar_t* file_name, const std::string& record) noexcept {
    if (file_name == nullptr || record.size() > 4096) return false;
    try {
      std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
      if (!lock.owns_lock() || !accepting_ || count_ == kCapacity) return false;
      auto& slot = records_[(head_ + count_) % kCapacity];
      slot.file_name = file_name;
      slot.record = record;
      ++count_;
      lock.unlock();
      cv_.notify_one();
      return true;
    } catch (...) { return false; }  // 诊断分配失败也不能让键盘钩子抛异常。
  }

  // 生命周期调用不可并发；先卸钩，再 stop，确保生产者已经停止。
  void stop() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      accepting_ = false;
      stopping_ = true;
      if (thread_.joinable()) thread_.request_stop();
    }
    cv_.notify_one();
    if (thread_.joinable()) thread_.join();
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& record : records_) record = {};
    head_ = count_ = 0;
  }

 private:
  struct Record {
    std::wstring file_name;
    std::string record;
  };

  void run(std::stop_token stop_token) {
    for (;;) {
      Record record;
      {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait(lock, [this, &stop_token] {
          return stopping_ || stop_token.stop_requested() || count_ != 0;
        });
        if (count_ == 0) return;
        record = std::move(records_[head_]);
        head_ = (head_ + 1) % kCapacity;
        --count_;
      }
      try { sink_(record.file_name, record.record); } catch (...) { /* 日志失败静默。 */ }
    }
  }

  Sink sink_;
  std::array<Record, kCapacity> records_{};
  std::mutex mutex_;
  std::condition_variable cv_;
  std::jthread thread_;
  std::size_t head_ = 0;
  std::size_t count_ = 0;
  bool accepting_ = false;
  bool stopping_ = false;
};

}  // namespace gui::debug_log
