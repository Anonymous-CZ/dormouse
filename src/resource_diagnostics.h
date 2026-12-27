// 运行时资源诊断：默认关闭，启用后按固定间隔采样当前进程并追加 CSV。
#pragma once

#include <memory>

namespace resource_diagnostics {

class Sampler {
 public:
  Sampler(const Sampler&) = delete;
  Sampler& operator=(const Sampler&) = delete;
  ~Sampler();

 private:
  friend std::unique_ptr<Sampler> start(int interval_sec);
  explicit Sampler(int interval_sec);
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// interval_sec <= 0 时不启动诊断。返回对象销毁时停止并 join 采样线程。
std::unique_ptr<Sampler> start(int interval_sec);

}  // namespace resource_diagnostics
