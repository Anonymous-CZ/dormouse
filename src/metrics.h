// 系统性能指标采集门面。
//
// 分层：本文件（采集，碰 Win32 / 厂商 DLL / WMI）→ metrics_math.h（纯逻辑，可单测）
//      → gui/metrics_host.cpp（后台线程 + 原子快照）→ gui/page_metrics.cpp（只画快照）。
//
// 两条硬约束：
//   1) **必须连续复用同一个 Collector 实例**：CPU 占用靠两次 GetSystemTimes /
//      GetProcessTimes 求增量，每拍新建实例永远算不出占用（第一拍恒为「不可用」是正常现象）。
//   2) 所有方法都可能阻塞（WMI 走 COM 代理、厂商驱动调用），**只允许在工作线程调用**，
//      绝不能在 UI 绘制帧里调（见 docs/display-control-feasibility.md 的「性能红线」）。
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "metrics_math.h"

namespace metrics {

// ── 单个进程的查询（结束进程 / 二次校验用）──
//
// 这三条与 Collector 无关，放在命名空间里是因为「云端 kill_process」与「本机榜单行内结束」
// 都要用同一份实现 —— 两处各写一遍必然在权限口径上漂移。

// 进程是否仍在运行。用于区分「进程已退出」与「打不开」：
// 前者是正常情况（用户手快 / 才发现时已经结束），后者才是权限问题。
bool process_alive(uint32_t pid);

// 查询进程名与可执行全路径。返回 false 表示**以 Medium 完整性打不开它**
// （已退出、或对方以更高权限运行）。路径可能为空（拿不到时），判据会据此跳过路径检查。
// 调用方必须把 false 当成「拒绝结束」的理由，而不是「名字为空所以放行」。
bool query_process(uint32_t pid, std::string& name, std::string& path);

class Collector {
 public:
  Collector();
  ~Collector();
  Collector(const Collector&) = delete;
  Collector& operator=(const Collector&) = delete;

  // 采集一拍系统读数（CPU / 内存 / GPU / GPU 温度 / GPU 风扇 / ACPI 热区温度）。
  metrics_math::SensorSample sample();

  // 采集进程列表（未排序；调用方用 metrics_math::top_n 取前三）。
  // with_gpu 为 true 时顺带填每进程 GPU 占用（无 GPU 后端或驱动不支持时该字段留空）。
  std::vector<metrics_math::ProcessUsage> sample_processes(bool with_gpu);

  unsigned logical_cores() const;
  metrics_math::Backend gpu_backend() const;

  // GPU 各项不可用的原因（空串 = 全部可用）。界面直接显示这段文案。
  std::string gpu_unavailable_reason() const;
  // ACPI 温度不可用的原因（空串 = 最近一次读取成功）。
  std::string cpu_temp_unavailable_reason() const;
  // 最近一次进程扫描中因权限不足读不到占用的进程数。非提升运行时会被系统进程刷高，
  // 界面据此如实说明「Top-N 可能漏掉高权限程序」，而不是显示 0 冒充「没占用」。
  int last_unreadable_processes() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace metrics
