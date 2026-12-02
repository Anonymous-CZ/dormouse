// ACPI 热区温度（CPU 温度的**唯一**可及路径）。
//
// 背景（详见 docs/metrics-monitoring-feasibility.md §2）：Windows 没有任何免驱动的用户态
// 接口能读到 CPU **封装**温度 —— Intel / AMD 都不提供，MSR 通道需要 ring0 驱动。
// 最接近「原生」的就是 root\wmi 的 MSAcpi_ThermalZoneTemperature，但它读的是 ACPI **热区**：
//   · 笔记本上常常可用（热区通常贴着 CPU/GPU 封装）；
//   · 桌面机上常年不报、或报一个恒定占位值；
//   · 不同主板差异极大，无法用同一套阈值横向比较。
//
// 因此本模块的产出一律只作**展示**，默认不参与高温守卫触发；是否信任由用户在设置里显式打开，
// 并且要过 metrics_math::acpi_trustworthy 的可信度校验（恒定 5 分钟不变判为占位值）。
#pragma once

#include <string>

namespace metrics {
namespace acpi_temp {

struct Reading {
  bool valid = false;
  int celsius = 0;
  // valid=false 时给出的原因（界面直接显示，不自己拼文案）。
  std::string unavailable_reason;
};

// 读一次。多条热区实例时取**最高**的一路：本功能要防的是过热，
// 取平均会把最热的那个热区摊平掉。
//
// **需要管理员权限（已实测确认）**：Xiaomi TM1801 / Win10 19045 上，非提升运行时
// `MSAcpi_ThermalZoneTemperature` 返回 **0 个实例且不报错**，提升后返回 **2 个实例**。
// 因此 valid=false 时必须区分「权限不足」与「固件未映射」两种原因（见 .cpp 的 is_elevated），
// 否则用户会以为自己的机器不支持，而实际上只要以管理员启动就能读到。
//
// 另一个实测细节：那两个热区里有一个报的是占位值（2732 → 换算后 0.05℃），
// metrics_math::acpi_celsius_from_raw 的区间过滤正好把它丢掉，只留下真实那一路（72℃）。
// 这条正是「宁可判为不可信也不给假温度」的兑现处，改动换算逻辑时务必回归。
//
// 本函数可能阻塞（WMI 走 COM 代理），只允许在工作线程调用。
Reading read();

}  // namespace acpi_temp
}  // namespace metrics
