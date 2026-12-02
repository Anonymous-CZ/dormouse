// GPU 指标后端：运行时动态加载厂商库（本期只有 NVIDIA NVML）。
//
// 为什么走动态加载而不是链接厂商 SDK：免管理员、免安装包体积、免分发许可问题 ——
// 没有 NVIDIA 驱动的机器上 LoadLibrary 失败即静默跳过，其余指标照常工作。
//
// 为什么本期只有 NVML（原计划的 ADLX 后置，见 docs/metrics-monitoring-feasibility.md §2）：
// NVML 是**扁平 C API**，手写函数指针表是安全的；而 AMD ADLX 导出的是 C++ 虚表接口
// （IADLXSystem → GetPerformanceMonitoringServices → ...），没有 SDK 头就无法正确绑定，
// 硬猜签名等于埋一个只在 AMD 机器上炸的雷。AMD 的接入方式留到后续：要么随包分发
// ADLX SDK（MIT，体积与许可需评估），要么换用已废弃但仍是扁平 C API 的 ADL。
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "metrics_math.h"

namespace metrics {
namespace gpu {

// GPU 读数。每个字段独立 valid：老驱动可能给得出占用率却给不出温度。
struct Reading {
  bool utilization_valid = false;
  double utilization_pct = 0;
  bool temp_valid = false;
  int temp_c = 0;
  // 风扇**转速（RPM）**：需要 NVIDIA 驱动 565 或更新版本（NVML 的 nvmlDeviceGetFanSpeedRPM）。
  bool fan_rpm_valid = false;
  int fan_rpm = 0;
  // 风扇**百分比**：老驱动只有这个。刻意与 RPM 分开两个字段 ——
  // 若把百分比当 RPM 用，「风扇超过 3000」这条判据会永远不触发（0~100 永远小于 3000），
  // 而界面上还显示得挺正常，属于最难发现的一类错误。
  bool fan_percent_valid = false;
  int fan_percent = 0;
};

struct ProcessUtilization {
  uint32_t pid = 0;
  double utilization_pct = 0;
};

// 厂商后端接口。所有方法可能阻塞（驱动调用），只允许在工作线程调用。
class Backend {
 public:
  virtual ~Backend() = default;
  virtual metrics_math::Backend kind() const = 0;
  // 读一次整机 GPU 读数（多卡时各项取最大值：要防的是最热的/最忙的那块）。
  virtual bool read(Reading& out) = 0;
  // 读每进程 GPU 占用。驱动/型号不支持时返回 false（调用方据此把进程的 gpu_valid 留空）。
  virtual bool read_processes(std::vector<ProcessUtilization>& out) = 0;
};

// 探测可用后端。返回 nullptr 时 *reason（若给出）是非空原因，界面直接显示。
std::unique_ptr<Backend> detect(std::string* reason);

}  // namespace gpu
}  // namespace metrics
