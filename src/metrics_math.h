// 性能监控的纯逻辑层（不 include <windows.h>、不碰 COM / 厂商 DLL，可由单测独立链接）。
//
// 为什么把这些规则单独成文件而不是写在采集层里：它们每一条错了都不会抛错、界面照样在动，
// 但用户会实打实地踩到 ——
//   1) CPU 口径：GetProcessTimes 差分得到的是「占用的 CPU 时间 / 墙钟时间」（占满一核 = 1.0），
//      而任务管理器的「进程 CPU%」是**整机**口径（合计 100%）。少除一次核数，8 核机器上
//      一个跑满单核的进程会被显示成 800%，Top-N 排序随之全错。
//   2) Top-N 确定性：值相同时若不按 pid 兜底，同一秒内两次采样的顺序可能不同，
//      表现为「列表每秒自己抖两下」；0 号进程是 System Idle Process，会长期霸榜且不可结束。
//   3) 阈值与「0 = 关闭」语义：传感器不可用（读不到温度）时**绝不能**判为越线，
//      否则高温守卫会凭一个不存在的读数去执行强制休眠。
//   4) 去抖：越线即发会让 GPU 温度在阈值附近跳一次就发一封邮件；同时缺失确认期与冷却
//      会在温度抖动时瞬间打满邮件额度。
//   5) ACPI 热区温度可信度：桌面机的热区常年报同一个占位值，若当成真温度，
//      「80 度自动休眠」就变成一条假判据。
//   6) 强杀黑名单：判错一次就是误杀系统进程的不可逆事故。
//
// 约定：所有「感知不到」的项一律用 valid 标志显式表达，并在界面上如实说明，
// 不做近似替代（沿用闲置检测「静音视频检测不可用」的降级范式）。
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace metrics_math {

// ───────────────────────── 常量与默认值 ─────────────────────────

// 本机采样节拍。1s 是「肉眼够实时」与「不为监控白白花 CPU」的折中；
// 上限 5s 防止把采样调到几乎看不出变化，下限 500ms 防止手改配置写出 1ms 空转。
inline constexpr int kDefaultPollMs = 1000;
inline constexpr int kMinPollMs = 500;
inline constexpr int kMaxPollMs = 5000;

// 「占用前三」的数量：需求原文就是 Top3。
inline constexpr size_t kTopCount = 3;
inline constexpr size_t kOverlayRowCount = 6;

// 云端聚合窗口：本地 1s 采样聚合成 1 条/60s（1440 行/天/设备）。
// 全量上传 1s 原始值是 86400 行/天/设备，写放大两个数量级，不做。
inline constexpr int kAggregateSpanSec = 60;

// 高温守卫默认阈值：需求原文「风扇转速超过 3000 或者 CPU 和 GPU 温度有一个超过 80 摄氏度」。
inline constexpr int kDefaultCpuMaxC = 80;
inline constexpr int kDefaultGpuMaxC = 80;
inline constexpr int kDefaultFanMaxRpm = 3000;

// 越线提醒到执行动作的倒计时（需求原文 30s）。下限 5s 是给人留出点「取消」的时间。
inline constexpr int kDefaultNotifySec = 30;
inline constexpr int kMinNotifySec = 5;
inline constexpr int kMaxNotifySec = 300;

// 预警去抖：越线需持续 60s、回落需持续 30s 才算一个边沿；同一指标 30 分钟内不重复发。
// 这三个数是需求里「自动推送预警」能成立的前提（否则温度抖动会打满邮件额度）。
inline constexpr int kDefaultConfirmSec = 60;
inline constexpr int kDefaultReleaseSec = 30;
inline constexpr int kDefaultCooldownSec = 1800;

// 一拍内统一决定本地和云端需求，避免两次独立切换产生短暂的全关或误开。
// 守卫只用传感器，提示需要完整进程表，页面、悬浮条和云端可以共用 CPU 排名。
struct SamplingPlan {
  bool page = false;
  bool guard = false;
  bool overlay = false;
  bool taskbar_tip = false;
  bool cloud = false;

  bool operator==(const SamplingPlan&) const = default;
  bool processes() const { return page || overlay || taskbar_tip || cloud; }
  bool active() const { return guard || processes(); }
  size_t cpu_count() const { return overlay ? kOverlayRowCount : (page || cloud ? kTopCount : 0); }
};

inline SamplingPlan sampling_plan(bool metrics_enabled, SamplingPlan consumers) {
  return metrics_enabled ? consumers : SamplingPlan{};
}

// 守卫触发后的冷却：防止刚休眠回来又被同一条越线立刻带走。与定时休眠计划撞车时守卫优先。
inline constexpr int kGuardCooldownSec = 600;

// ───────────────────────── 采集后端 ─────────────────────────

// 只有厂商 SDK 才能给出 GPU 温度与风扇（见 docs/metrics-monitoring-feasibility.md §2）。
// Intel 后端本期不做：Intel 机器显示「GPU 温度不支持」，其余功能照常。
enum class Backend { None, Nvml, Adlx };

inline const char* backend_name(Backend backend) {
  switch (backend) {
    case Backend::Nvml:
      return "nvml";
    case Backend::Adlx:
      return "adlx";
    case Backend::None:
    default:
      return "none";
  }
}

// 展示名（界面直接画这一行，说明数值是从哪来的）。
inline const char* backend_display(Backend backend) {
  switch (backend) {
    case Backend::Nvml:
      return "NVIDIA NVML";
    case Backend::Adlx:
      return "AMD ADLX";
    case Backend::None:
    default:
      return "无";
  }
}

inline std::string ascii_lower(const std::string& text) {
  std::string out = text;
  for (char& c : out) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return out;
}

// 后端键名反解（配置 / 云端快照里存的是字符串）。未知一律 None，不猜。
inline Backend backend_from_key(const std::string& key) {
  const std::string lower = ascii_lower(key);
  if (lower == "nvml") return Backend::Nvml;
  if (lower == "adlx") return Backend::Adlx;
  return Backend::None;
}

// ───────────────────────── 采样数据结构 ─────────────────────────

// 一拍的系统级读数。每个字段都带 valid：读不到就是读不到，不用 0 冒充
// （0% 占用和「读不到」在界面上是完全不同的两件事）。
struct SensorSample {
  bool cpu_pct_valid = false;
  double cpu_pct = 0;  // 整机口径，0~100
  bool mem_pct_valid = false;
  double mem_pct = 0;  // 物理内存占用率，0~100
  bool gpu_pct_valid = false;
  double gpu_pct = 0;  // GPU 引擎占用率，0~100
  bool gpu_temp_valid = false;
  int gpu_temp_c = 0;
  bool fan_valid = false;
  int fan_rpm = 0;  // 仅 GPU 风扇：CPU / 机箱风扇在 Windows 上无免驱动接口
  // GPU 风扇**百分比**（仅展示）。刻意与 RPM 分成两个字段：
  // 把百分比当 RPM 去比「超过 3000」会永远不触发，而界面上看起来一切正常 ——
  // 属于最难发现的一类错误（需要 NVIDIA 驱动 565+ 才给得出 RPM）。
  bool fan_percent_valid = false;
  int fan_percent = 0;
  bool cpu_temp_valid = false;
  int cpu_temp_c = 0;  // ACPI 热区，默认只展示、不参与守卫
  bool cpu_temp_trusted = false;
  Backend backend = Backend::None;
  // 降级原因（空串 = 全部可用）。界面直接显示它，不自己拼文案。
  std::string unavailable_reason;
};

// 单进程占用。cpu_pct 与 SystemSensorSample 同口径（整机 0~100），
// 这样 Top-N 排序与整机读数对得上，也不会出现 800% 这种数字。
struct ProcessUsage {
  uint32_t pid = 0;
  std::string name;
  double cpu_pct = 0;
  double mem_mb = 0;
  double gpu_pct = 0;
  bool gpu_valid = false;  // 无 GPU 后端时全 false，GPU 榜因此为空而不是一串 0
};

// ───────────────────────── CPU 口径换算 ─────────────────────────

// 逻辑核数：0（查不到）按 1 处理，避免后续除零。
inline unsigned normalize_logical_cores(unsigned cores) { return cores == 0 ? 1u : cores; }

// 整机 CPU 占用：GetSystemTimes 的 kernel 时间**包含** idle，所以 busy = kernel + user - idle。
// 时钟回拨 / 计数器被重置时会出现 idle > kernel，此时钳到 0（不出负数）。
inline double system_cpu_pct(uint64_t idle, uint64_t kernel, uint64_t user) {
  const uint64_t total = kernel + user;
  if (total == 0) return 0.0;
  if (idle >= total) return 0.0;
  const double pct = static_cast<double>(total - idle) * 100.0 / static_cast<double>(total);
  return pct > 100.0 ? 100.0 : pct;
}

// 进程 CPU 占用 → 整机口径百分比。
// cpu_delta / wall_delta 都是 100ns 单位（FILETIME 差分），cores 为逻辑核数。
// 上限钳到 100：多线程进程在采样抖动下可能出现「CPU 时间差 > 墙钟 × 核数」的瞬时值。
inline double process_cpu_pct(uint64_t cpu_delta, uint64_t wall_delta, unsigned cores) {
  if (wall_delta == 0) return 0.0;
  const double pct = static_cast<double>(cpu_delta) * 100.0 /
                     (static_cast<double>(wall_delta) * static_cast<double>(normalize_logical_cores(cores)));
  if (pct <= 0.0) return 0.0;
  return pct > 100.0 ? 100.0 : pct;
}

// ───────────────────────── Top-N ─────────────────────────

enum class SortKey { Cpu, Memory, Gpu };

// 取前 n 名。返回值是新数组，不修改入参（调用方可能持有原引用做 diff）。
//   · 排除 pid 0（System Idle Process）：它长期霸占 CPU 榜第一且不可结束；
//   · 按 Gpu 排序时只保留 gpu_valid 的进程：否则无 NVIDIA/AMD 的机器会排出一串全 0 的
//     「GPU Top3」，看起来像真的；
//   · 值相同时按 pid 升序兜底，保证同一秒内两次采样顺序一致（列表不自己抖）。
inline bool ranks_before(const ProcessUsage& a, const ProcessUsage& b, SortKey key) {
  const auto value_of = [key](const ProcessUsage& p) {
    if (key == SortKey::Memory) return p.mem_mb;
    if (key == SortKey::Gpu) return p.gpu_pct;
    return p.cpu_pct;
  };
  const double av = value_of(a);
  const double bv = value_of(b);
  return av != bv ? av > bv : a.pid < b.pid;
}

inline std::vector<ProcessUsage> top_n(const std::vector<ProcessUsage>& all, size_t n, SortKey key) {
  if (n == 0 || all.empty()) return {};
  // 只排序指针，最终入榜的进程才复制名称。指针不会离开本函数。
  std::vector<const ProcessUsage*> candidates;
  candidates.reserve(all.size());
  for (const auto& process : all) {
    if (process.pid == 0 || (key == SortKey::Gpu && !process.gpu_valid)) continue;
    candidates.push_back(&process);
  }
  n = (std::min)(n, candidates.size());
  std::partial_sort(candidates.begin(), candidates.begin() + static_cast<std::ptrdiff_t>(n),
                    candidates.end(), [key](const auto* a, const auto* b) {
                      return ranks_before(*a, *b, key);
                    });
  std::vector<ProcessUsage> result;
  result.reserve(n);
  for (size_t i = 0; i < n; ++i) result.push_back(*candidates[i]);
  return result;
}

// 分钟榜按单拍峰值取前三，同一 PID 可多次入榜。已被挤出前三的记录不可能再回榜。
inline void merge_cpu_peaks(std::vector<ProcessUsage>& peaks, const std::vector<ProcessUsage>& rows) {
  for (const auto& row : rows) {
    if (row.pid == 0) continue;
    const auto pos = std::upper_bound(peaks.begin(), peaks.end(), row, [](const auto& a, const auto& b) {
      return ranks_before(a, b, SortKey::Cpu);
    });
    if (pos == peaks.end() && peaks.size() == kTopCount) continue;
    peaks.insert(pos, row);
    if (peaks.size() > kTopCount) peaks.pop_back();
  }
}

// ───────────────────────── 阈值与越线判定 ─────────────────────────

enum class GuardAction { Hibernate, Sleep };

inline GuardAction guard_action_from_key(const std::string& key) {
  // 默认休眠：本工具就叫 dormouse，且防过热场景下休眠比睡眠更彻底
  // （睡眠仍会给内存供电、风扇通常停转，热量反而可能积在机箱里）。
  return ascii_lower(key) == "sleep" ? GuardAction::Sleep : GuardAction::Hibernate;
}

inline const char* guard_action_key(GuardAction action) {
  return action == GuardAction::Sleep ? "sleep" : "hibernate";
}

// 通知时长钳制。注意 0 不是「关闭」—— 关闭由 guard_enabled 负责，
// 这里给 0 只会让倒计时肉眼看不见，所以按需求下限处理。
inline int normalize_notify_sec(int seconds) {
  if (seconds < kMinNotifySec) return kMinNotifySec;
  if (seconds > kMaxNotifySec) return kMaxNotifySec;
  return seconds;
}

// 阈值上限：手改配置写出离谱值时钳到边界（与 wake_keepawake::normalize_minutes 同款）。
// 0 = 该项关闭，因此下限是 0 而不是 1。
inline constexpr int kMaxTempLimitC = 150;
inline constexpr int kMaxFanLimitRpm = 20000;

inline int normalize_temp_limit(int celsius) {
  if (celsius < 0) return 0;
  return celsius > kMaxTempLimitC ? kMaxTempLimitC : celsius;
}

inline int normalize_fan_limit(int rpm) {
  if (rpm < 0) return 0;
  return rpm > kMaxFanLimitRpm ? kMaxFanLimitRpm : rpm;
}

// 阈值输入框解析：只接受纯整数（容忍首尾空白），其余一律 false
// —— 空串、负数、小数、带单位后缀、超上限、超长数字全部拒绝，且**不静默钳制**：
// 调用方在 false 时应 Toast 提示且不写配置（与 wake_keepawake::parse_minutes 同一策略）。
// 钳制只用于「读取可能被手改过的配置文件」这条路。
inline bool parse_int_in_range(const std::string& text, int min_value, int max_value, int& out) {
  const size_t begin = text.find_first_not_of(" \t\r\n");
  if (begin == std::string::npos) return false;
  const size_t end = text.find_last_not_of(" \t\r\n");
  int value = 0;
  for (size_t i = begin; i <= end; ++i) {
    const char c = text[i];
    if (c < '0' || c > '9') return false;
    value = value * 10 + (c - '0');
    // 越界即拒绝，顺带把中间值钉在 int 安全范围内（不会溢出成负数）。
    if (value > max_value) return false;
  }
  if (value < min_value) return false;
  out = value;
  return true;
}

struct Thresholds {
  bool guard_enabled = false;
  int cpu_max_c = kDefaultCpuMaxC;      // <= 0 表示该项关闭
  int gpu_max_c = kDefaultGpuMaxC;      // <= 0 表示该项关闭
  int fan_max_rpm = kDefaultFanMaxRpm;  // <= 0 表示该项关闭
  int notify_sec = kDefaultNotifySec;
  // 是否信任 ACPI 热区温度作为守卫判据。默认关闭：热区 ≠ 封装温度，
  // 拿它驱动「强制休眠」等于给用户一个假的安全感。
  bool trust_acpi_cpu = false;
};

enum GuardMetric {
  kGuardNone = 0,
  kGuardCpuTemp = 1,
  kGuardGpuTemp = 2,
  kGuardFan = 4,
};

// 返回越线项的位掩码。三条硬约束：
//   · 守卫关闭 → 永远 None；
//   · 阈值为 0 / 负数 → 该项关闭（与项目「0 = 关闭」的既有语义一致）；
//   · 传感器不可用 → 不参与（绝不能凭一个不存在的读数触发休眠）；
//   · CPU 温度额外要求 acpi_trusted（用户在设置里显式信任）。
inline int exceeded_metrics(const SensorSample& sample, const Thresholds& thresholds, bool acpi_trusted) {
  if (!thresholds.guard_enabled) return kGuardNone;
  int mask = kGuardNone;
  if (thresholds.cpu_max_c > 0 && acpi_trusted && sample.cpu_temp_valid &&
      sample.cpu_temp_c > thresholds.cpu_max_c) {
    mask |= kGuardCpuTemp;
  }
  if (thresholds.gpu_max_c > 0 && sample.gpu_temp_valid && sample.gpu_temp_c > thresholds.gpu_max_c) {
    mask |= kGuardGpuTemp;
  }
  if (thresholds.fan_max_rpm > 0 && sample.fan_valid && sample.fan_rpm > thresholds.fan_max_rpm) {
    mask |= kGuardFan;
  }
  return mask;
}

// 位掩码 → 文案（顺序固定 CPU → GPU → 风扇，界面与通知共用一份，避免两处各拼一次而漂移）。
inline std::string describe_guard_metrics(int mask) {
  std::string out;
  const auto append = [&out](const char* label) {
    if (!out.empty()) out += "、";
    out += label;
  };
  if (mask & kGuardCpuTemp) append("CPU 温度");
  if (mask & kGuardGpuTemp) append("GPU 温度");
  if (mask & kGuardFan) append("风扇转速");
  return out;
}

// ───────────────────────── 预警去抖 ─────────────────────────

// 单个指标的去抖状态。pending_* 表示「正在计时的相反状态」：
// 确认期满才翻转 breached 并吐一个边沿，中途抖动则清零重来。
struct AlertDebounce {
  bool breached = false;
  bool pending_breached = false;
  int64_t pending_since_ms = 0;  // 0 = 当前没有在计时
};

enum class AlertEdge { None, Raised, Cleared };

// 推进一步。now_ms 为 epoch 毫秒，confirm_ms / release_ms 为确认窗口（<=0 表示立即确认）。
// 幂等：状态不变时反复调用只会得到 None（不会重复发通知）。
inline AlertEdge update_alert(AlertDebounce& state, bool condition, int64_t now_ms, int confirm_ms,
                              int release_ms) {
  if (condition == state.breached) {
    // 与已确认状态一致：取消在途计时，避免「持续越线」被当成新的边沿。
    state.pending_since_ms = 0;
    return AlertEdge::None;
  }

  const int64_t need = condition ? confirm_ms : release_ms;
  if (need <= 0) {
    // 0 窗口 = 立即确认。不能要求「等下一拍」，否则配置成 0 反而变慢。
    state.breached = condition;
    state.pending_breached = condition;
    state.pending_since_ms = 0;
    return condition ? AlertEdge::Raised : AlertEdge::Cleared;
  }

  if (state.pending_since_ms == 0 || state.pending_breached != condition) {
    state.pending_breached = condition;
    state.pending_since_ms = now_ms;
    return AlertEdge::None;
  }
  // 时钟回拨（NTP 校时、或采样被系统睡眠打断）：按新的时间点重新计时，
  // 否则会卡在 pending 里永不产生边沿。
  if (now_ms < state.pending_since_ms) {
    state.pending_since_ms = now_ms;
    return AlertEdge::None;
  }
  if (now_ms - state.pending_since_ms >= need) {
    state.breached = condition;
    state.pending_since_ms = 0;
    return condition ? AlertEdge::Raised : AlertEdge::Cleared;
  }
  return AlertEdge::None;
}

// 冷却：同一指标在上次发送后 cooldown_ms 内不再发（只用于 Raised 边沿；
// Cleared 必须无条件发，否则用户会以为还在越线）。
inline bool cooldown_elapsed(int64_t last_ms, int64_t now_ms, int cooldown_ms) {
  if (last_ms <= 0) return true;
  return now_ms - last_ms >= cooldown_ms;
}

// ───────────────────────── ACPI 热区温度可信度 ─────────────────────────

inline constexpr int kAcpiMinC = 10;
inline constexpr int kAcpiMaxC = 120;

// MSAcpi_ThermalZoneTemperature 的 CurrentTemperature 按规范是**开尔文的十分之一**
// （℃ = 值/10 − 273.15）。但现实中确有驱动按「摄氏度的十分之一」上报，此时按规范换算
// 会得到 −228℃ 这种一眼假的数。这里两条口径都试一次，只接受落在合理区间的那个；
// 都不合理就返回 false（宁可不显示，也不给一个假温度去驱动「80 度自动休眠」）。
inline bool acpi_celsius_from_raw(long raw, int& celsius) {
  const double kelvin_route = static_cast<double>(raw) / 10.0 - 273.15;
  if (kelvin_route >= static_cast<double>(kAcpiMinC) && kelvin_route <= static_cast<double>(kAcpiMaxC)) {
    celsius = static_cast<int>(kelvin_route + (kelvin_route >= 0 ? 0.5 : -0.5));
    return true;
  }
  const double celsius_route = static_cast<double>(raw) / 10.0;
  if (celsius_route >= static_cast<double>(kAcpiMinC) && celsius_route <= static_cast<double>(kAcpiMaxC)) {
    celsius = static_cast<int>(celsius_route + 0.5);
    return true;
  }
  return false;
}
// 恒定多久判为占位值。5 分钟是「空闲时机箱温度确实可能纹丝不动」与
// 「桌面机热区常年报同一个数」的折中；宁可误判为不可信，也不拿假温度驱动休眠。
inline constexpr int64_t kAcpiConstantMs = 5LL * 60 * 1000;

struct AcpiMemory {
  bool has_value = false;
  int last_c = 0;
  int64_t changed_at_ms = 0;  // 最近一次读数**发生变化**的时刻
};

// 观测一次读数。越界值直接丢弃且**不覆盖**上一拍的有效值
// （否则一次 WMI 抖动会把好数据擦成垃圾数）。
inline void acpi_observe(AcpiMemory& memory, int value_c, int64_t now_ms) {
  if (value_c < kAcpiMinC || value_c > kAcpiMaxC) return;
  if (!memory.has_value || memory.last_c != value_c) {
    memory.has_value = true;
    memory.last_c = value_c;
    memory.changed_at_ms = now_ms;
    return;
  }
  memory.has_value = true;
}

// 是否可信。刚观测到（观察期不足）先信：机器刚启动时空闲温度确实可能不变。
inline bool acpi_trustworthy(const AcpiMemory& memory, int64_t now_ms) {
  if (!memory.has_value) return false;
  return now_ms - memory.changed_at_ms < kAcpiConstantMs;
}

// ───────────────────────── 云端聚合（1s 采样 → 60s 一条） ─────────────────────────

// 占用率取平均、温度与风扇取峰值。平均值会把「一瞬间烧到 90 度」摊平，
// 历史曲线就失去意义（而预警恰恰关心峰值）。
//
// ⚠️ 每个字段都必须**各自**记有效样本数。早期版本只有 count，除以它算平均：
// GPU 占用 / 温度在 AMD、Intel 机器上整分钟都读不到（没有可用后端），
// 于是「30 个样本里只有 1 个读到 GPU=80%」会被算成 80/30 = 2.7% ——
// 不是「略微偏低」，而是**量级错误**，且界面和曲线上都看不出异常。
// 这类「分母用了别的字段的计数」的缺陷只能靠断言钉住（见 test_metrics_math）。
struct SampleAggregate {
  int count = 0;
  int cpu_n = 0;
  double cpu_sum = 0;
  int mem_n = 0;
  double mem_sum = 0;
  int gpu_n = 0;
  double gpu_sum = 0;
  int cpu_temp_max = -1;
  int gpu_temp_max = -1;
  int fan_max = -1;
};

inline void aggregate_add(SampleAggregate& aggregate, const SensorSample& sample) {
  // 一个有效项都没有的样本不计入：否则会把「读不到」当成 0 拉低平均。
  const bool any_valid = sample.cpu_pct_valid || sample.mem_pct_valid || sample.gpu_pct_valid ||
                         sample.cpu_temp_valid || sample.gpu_temp_valid || sample.fan_valid;
  if (!any_valid) return;

  ++aggregate.count;
  if (sample.cpu_pct_valid) {
    aggregate.cpu_sum += sample.cpu_pct;
    ++aggregate.cpu_n;
  }
  if (sample.mem_pct_valid) {
    aggregate.mem_sum += sample.mem_pct;
    ++aggregate.mem_n;
  }
  if (sample.gpu_pct_valid) {
    aggregate.gpu_sum += sample.gpu_pct;
    ++aggregate.gpu_n;
  }
  if (sample.cpu_temp_valid && sample.cpu_temp_c > aggregate.cpu_temp_max) {
    aggregate.cpu_temp_max = sample.cpu_temp_c;
  }
  if (sample.gpu_temp_valid && sample.gpu_temp_c > aggregate.gpu_temp_max) {
    aggregate.gpu_temp_max = sample.gpu_temp_c;
  }
  if (sample.fan_valid && sample.fan_rpm > aggregate.fan_max) {
    aggregate.fan_max = sample.fan_rpm;
  }
}

inline bool aggregate_ready(const SampleAggregate& aggregate, int expected_count) {
  return aggregate.count >= expected_count;
}

// ───────────────────────── 云端一条采样的字段（纯结构） ─────────────────────────
//
// 刻意不绑定任何 JSON 库：metrics_math.h 的规矩是零外部依赖（单测直接链它）。
// 真正的 nlohmann 序列化在 metrics_host 里，那边只做机械搬运。
//
// 字段缺失（valid = false）与「读到 0」必须区分开，这是**服务端契约**：
// report_device_metrics 里 metric_pct_ok / metric_temp_ok 把 null 视为「传感器不可用」
// 的合法值，而 0 会被当成真的 0 存进库 —— 历史曲线随之出现深 V 形假谷底，
// 且高温守卫生效时无法区分「凉快了」和「读不到」。
struct CloudSampleFields {
  int64_t ts_ms = 0;
  double cpu_pct = 0;
  bool cpu_pct_valid = false;
  double mem_pct = 0;
  bool mem_pct_valid = false;
  double gpu_pct = 0;
  bool gpu_pct_valid = false;
  int gpu_temp_c = 0;
  bool gpu_temp_valid = false;
  int cpu_temp_c = 0;
  bool cpu_temp_valid = false;
  int fan_rpm = 0;
  bool fan_valid = false;
  bool acpi_trusted = false;
  const char* backend = "none";
  // 因权限不足读不到占用的进程数（非提升运行时被系统进程刷高）。
  // 上报它是为了让**网页端也能如实说明「榜单可能漏掉高权限程序」**：
  // 只在本机页面写这句话，网页端就会把一个残缺的榜单当成完整的。
  int unreadable_processes = 0;
  std::vector<ProcessUsage> top;
};

// 一分钟聚合 → 云端字段。占用率取**该字段自己的**平均，温度与风扇取峰值。
inline CloudSampleFields aggregate_to_fields(const SampleAggregate& aggregate, int64_t bucket_ms) {
  CloudSampleFields out;
  out.ts_ms = bucket_ms;
  if (aggregate.cpu_n > 0) {
    out.cpu_pct = aggregate.cpu_sum / aggregate.cpu_n;
    out.cpu_pct_valid = true;
  }
  if (aggregate.mem_n > 0) {
    out.mem_pct = aggregate.mem_sum / aggregate.mem_n;
    out.mem_pct_valid = true;
  }
  if (aggregate.gpu_n > 0) {
    out.gpu_pct = aggregate.gpu_sum / aggregate.gpu_n;
    out.gpu_pct_valid = true;
  }
  // 峰值在 aggregate_add 里已按「读到过」维护（-1 = 这一分钟一次都没读到）。
  if (aggregate.gpu_temp_max >= 0) {
    out.gpu_temp_c = aggregate.gpu_temp_max;
    out.gpu_temp_valid = true;
  }
  if (aggregate.cpu_temp_max >= 0) {
    out.cpu_temp_c = aggregate.cpu_temp_max;
    out.cpu_temp_valid = true;
  }
  if (aggregate.fan_max >= 0) {
    out.fan_rpm = aggregate.fan_max;
    out.fan_valid = true;
  }
  return out;
}

// 附上「占用前三」榜单。limit 之外的直接丢：服务端也会截到 8 条，
// 两边各截一次是刻意的（客户端少传、服务端兜底防脏数据）。
inline void append_top_rows(CloudSampleFields& fields, const std::vector<ProcessUsage>& rows,
                            size_t limit) {
  const size_t count = rows.size() < limit ? rows.size() : limit;
  fields.top.assign(rows.begin(), rows.begin() + static_cast<std::ptrdiff_t>(count));
}

// ───────────────────────── 格式化（界面与通知共用一份，避免各写一份而漂移） ─────────────────────────

inline std::string format_percent(double value) {
  char buffer[32] = {0};
  std::snprintf(buffer, sizeof(buffer), "%.1f%%", value);
  return std::string(buffer);
}

inline std::string format_memory(double megabytes) {
  char buffer[32] = {0};
  if (megabytes >= 1024.0) {
    std::snprintf(buffer, sizeof(buffer), "%.1f GB", megabytes / 1024.0);
  } else {
    std::snprintf(buffer, sizeof(buffer), "%.0f MB", megabytes);
  }
  return std::string(buffer);
}

inline std::string format_rpm(int rpm) {
  char buffer[32] = {0};
  std::snprintf(buffer, sizeof(buffer), "%d RPM", rpm);
  return std::string(buffer);
}

// 温度不可用时显示 "--"：不给假数字，界面上一眼能看出「这项读不到」。
inline std::string format_temp(bool valid, int celsius) {
  if (!valid) return "--";
  char buffer[32] = {0};
  std::snprintf(buffer, sizeof(buffer), "%d °C", celsius);
  return std::string(buffer);
}

// ───────────────────────── 强杀规则 ─────────────────────────

inline bool ascii_equal_ci(const std::string& a, const std::string& b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    char ca = a[i];
    char cb = b[i];
    if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca - 'A' + 'a');
    if (cb >= 'A' && cb <= 'Z') cb = static_cast<char>(cb - 'A' + 'a');
    if (ca != cb) return false;
  }
  return true;
}

// 系统关键进程：结束它们会直接导致蓝屏 / 桌面消失 / 无法登录。
// 名单取保守口径（宁可多拒几个，也不要漏一个）。
inline bool is_protected_process_name(const std::string& name) {
  static const char* const kProtected[] = {
      "system",          "registry",         "memory compression", "secure system",
      "idle",            "csrss.exe",        "wininit.exe",        "smss.exe",
      "services.exe",    "lsass.exe",        "winlogon.exe",       "dwm.exe",
      "spoolsv.exe",     "svchost.exe",      "fontdrvhost.exe",    "lsaiso.exe",
      "searchhost.exe",  "shellexperiencehost.exe", "startmenuexperiencehost.exe",
      "msmpeng.exe",     "nissrv.exe",       "securityhealthservice.exe",
      "audiodg.exe",     "conhost.exe",      "wudfhost.exe",       "runtimebroker.exe",
      "sihost.exe",      "taskhostw.exe",    "ctfmon.exe",         "explorer.exe",
  };
  const std::string lower = ascii_lower(name);
  if (lower.empty()) return false;
  for (const char* candidate : kProtected) {
    if (lower == candidate) return true;
  }
  return false;
}

// 系统目录下的可执行文件一律拒绝：即便名字不在名单里，System32 里的东西
// 也不该由远程指令结束。按**目录段**判断，不能用 contains —— 否则
// "C:\Windows\System32Backup\x.exe" 会被误判为系统目录。
inline bool is_protected_path(const std::string& path) {
  if (path.empty()) return false;
  std::string lower = ascii_lower(path);
  for (char& c : lower) {
    if (c == '/') c = '\\';
  }
  // 段匹配：候选目录段前后都必须落在分隔符（或字符串边界）上。
  // 不能用裸 contains —— 那样 "C:\Windows\System32Backup\x.exe" 也会被误判为系统目录。
  const auto contains_segment = [&lower](const char* segment) {
    const std::string needle(segment);
    size_t pos = lower.find(needle);
    while (pos != std::string::npos) {
      const bool left_edge = pos == 0 || lower[pos - 1] == '\\';
      const size_t end = pos + needle.size();
      const bool right_edge = end == lower.size() || lower[end] == '\\';
      if (left_edge && right_edge) return true;
      pos = lower.find(needle, pos + 1);
    }
    return false;
  };
  return contains_segment("windows\\system32") || contains_segment("windows\\syswow64") ||
         contains_segment("windows\\winsxs");
}

struct KillTarget {
  uint32_t pid = 0;
  std::string name;   // 实际进程名
  std::string path;   // 可执行全路径（可能为空，空则跳过路径判定）
  // 期望名比对结果（网页下发时带 expected_name，客户端比对后传入）：
  // PID 会被系统复用，不比名字就有误杀别的进程的风险。
  bool name_matches = true;
  // 能否以 Medium 完整性打开。打不开说明对方以更高权限运行，直接拒绝（不尝试拉高自己）。
  bool openable_medium = true;
  bool is_self = false;
};

struct KillDecision {
  bool allowed = true;
  const char* reason = "";  // 拒绝原因（中文，界面直接显示；必须给出，不允许静默失败）
};

// 判定顺序即优先级：先判最危险 / 最明确的，命中最具体的原因。
//
// 「打不开」必须排在「名字不符」**之前**：打不开时名字根本读不出来，此时 name_matches
// 必然为 false，若先判名字不符，界面会对每一个以更高权限运行的进程说「PID 可能已被复用」——
// 原因说错了比没有原因更糟（用户会去查一个不存在的问题）。实测截图暴露过这一条。
inline KillDecision evaluate_kill(const KillTarget& target) {
  if (target.pid == 0 || target.pid == 4) {
    return {false, "系统关键进程（PID 0 / 4），禁止结束"};
  }
  if (target.is_self) {
    return {false, "不能结束 dormouse 自身"};
  }
  if (!target.openable_medium) {
    return {false, "受保护进程（以更高权限运行），已拒绝"};
  }
  if (!target.name_matches) {
    return {false, "进程名与预期不符（PID 可能已被复用），已拒绝"};
  }
  if (is_protected_process_name(target.name)) {
    return {false, "系统关键进程，禁止结束"};
  }
  if (is_protected_path(target.path)) {
    return {false, "系统目录下的程序，禁止结束"};
  }
  return {true, ""};
}

}  // namespace metrics_math
