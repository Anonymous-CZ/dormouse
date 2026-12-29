// DXGI 设备缓存的互斥与空闲期限，时钟由调用方传入（GetTickCount64，毫秒）。
#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>

namespace screenshot::dxgi {

class DeviceCacheLifetime {
 public:
  // 探测、抓屏和退出共用这把锁。先撤销旧期限，避免驱动泵消息时心跳重入同一把锁。
  [[nodiscard]] std::unique_lock<std::mutex> acquire() {
    std::unique_lock lock(mutex_);
    deadline_.store(0, std::memory_order_relaxed);
    return lock;
  }

  // 仍持锁且设备有效时调用。从操作结束计时，连续截图不必反复创建设备。
  void mark_idle(std::uint64_t now) {
    deadline_.store(now + kIdleMs, std::memory_order_relaxed);
  }

  // 未到期时只读原子值。若探测或抓屏抢先拿了锁，跳过本拍，绝不等待；
  // 拿到锁后重新检查，避免在两次检查间已经续期的设备被旧心跳释放。
  [[nodiscard]] std::unique_lock<std::mutex> try_expire(std::uint64_t now) {
    if (!expired(now)) return {};
    std::unique_lock lock(mutex_, std::try_to_lock);
    if (!lock || !expired(now)) return {};
    deadline_.store(0, std::memory_order_relaxed);
    return lock;
  }

 private:
  bool expired(std::uint64_t now) const {
    const auto deadline = deadline_.load(std::memory_order_relaxed);
    return deadline != 0 && now >= deadline;
  }

  static constexpr std::uint64_t kIdleMs = 30'000;
  std::atomic<std::uint64_t> deadline_{0};
  std::mutex mutex_;
};

}  // namespace screenshot::dxgi
