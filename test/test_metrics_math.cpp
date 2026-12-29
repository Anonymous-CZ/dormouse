// 单元测试：性能监控纯逻辑（src/metrics_math.h）。
// 该头刻意不 include <windows.h>，也不触碰厂商 DLL，因此本测试可独立链接运行。
//
// 为什么这些规则值得单独钉死：它们每一条错了都不会立刻暴露，但用户会实打实地踩到 ——
//   · CPU 口径：任务管理器的「进程 CPU%」是**整机**口径（合计 100%），而 GetProcessTimes
//     差分得到的是「占用的 CPU 时间 / 墙钟时间」（占满一核 = 1.0）。少除一次核数，
//     8 核机器上 Top-N 会把一个跑满单核的进程显示成 800%。
//   · Top-N 稳定性：值相同时若不按 pid 兜底，同一秒内两次采样可能给出不同顺序，
//     表现为「列表每秒自己抖两下」。
//   · 去抖：越线即发会让 GPU 温度在阈值附近跳一次就发一封邮件；冷却缺失会打满邮件额度。
//   · ACPI 可信度：恒定占位值若被当成真温度，高温守卫会用它去驱动「强制休眠」。
//   · 强杀黑名单：判错一次就是「误杀系统进程」的不可逆事故。
//   · 采样按需：避免离线空闲仍枚举进程、仅守卫时扫描进程，或隐藏主窗后丢失提示和远控历史。
//
// 覆盖点：核心数归一、整机/进程 CPU 口径、Top-N（含空输入与 0/4 号进程）、阈值位掩码、
//        去抖四边沿与时钟回拨、冷却、ACPI 可信度、云端聚合、格式化、后端名映射、强杀规则。
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "metrics_math.h"

namespace {

int g_fail = 0;

#define CHECK(cond, name)                                                     \
  do {                                                                        \
    if (cond) {                                                               \
      std::printf("[PASS] %s\n", name);                                       \
    } else {                                                                  \
      std::printf("[FAIL] %s\n", name);                                       \
      ++g_fail;                                                               \
    }                                                                         \
  } while (0)

// 浮点比较：口径换算里有除法，不能用 == 钉死（避免把舍入误差当成回归）。
#define CHECK_NEAR(actual, expected, name)                                    \
  do {                                                                        \
    const double a_ = static_cast<double>(actual);                            \
    const double e_ = static_cast<double>(expected);                          \
    if (std::fabs(a_ - e_) <= 1e-6) {                                         \
      std::printf("[PASS] %s\n", name);                                       \
    } else {                                                                  \
      std::printf("[FAIL] %s (actual=%g expected=%g)\n", name, a_, e_);        \
      ++g_fail;                                                               \
    }                                                                         \
  } while (0)

using namespace metrics_math;

// ───────────────────────── 核心数归一 ─────────────────────────

void test_normalize_logical_cores() {
  // 0 是上游「查不到」的表示，必须当 1 处理：否则后面会除零。
  CHECK(normalize_logical_cores(0) == 1, "cores 0 -> 1（不除零）");
  CHECK(normalize_logical_cores(1) == 1, "cores 1 原样");
  CHECK(normalize_logical_cores(8) == 8, "cores 8 原样");
  CHECK(normalize_logical_cores(128) == 128, "cores 128 原样（上限不截断）");
}

// ───────────────────────── 整机 CPU 口径 ─────────────────────────

void test_system_cpu_pct() {
  // GetSystemTimes 的 kernel 时间**包含** idle，所以 busy = kernel + user - idle。
  CHECK_NEAR(system_cpu_pct(0, 0, 0), 0.0, "全 0 不除零");
  CHECK_NEAR(system_cpu_pct(50, 100, 0), 50.0, "busy 50 / total 100 = 50%");
  CHECK_NEAR(system_cpu_pct(90, 100, 0), 10.0, "idle 90% -> 10%");
  CHECK_NEAR(system_cpu_pct(0, 100, 100), 100.0, "全忙 = 100%");
  // 异常输入（idle 比 kernel 还大，说明采样被时钟回拨或计数器重置打断）→ 钳到 0，不能出负数。
  CHECK_NEAR(system_cpu_pct(200, 100, 0), 0.0, "idle > kernel 时钳到 0");
}

// ───────────────────────── 进程 CPU 口径（整机口径） ─────────────────────────

void test_process_cpu_pct() {
  const uint64_t one_second = 10000000ULL;  // 100ns 单位

  // 占满 1 核：单核机器 = 100%，8 核机器 = 12.5%（与任务管理器一致）。
  CHECK_NEAR(process_cpu_pct(one_second, one_second, 1), 100.0, "单核跑满 = 100%");
  CHECK_NEAR(process_cpu_pct(one_second, one_second, 8), 12.5, "8 核跑满一核 = 12.5%");
  CHECK_NEAR(process_cpu_pct(2 * one_second, one_second, 8), 25.0, "8 核跑满两核 = 25%");
  CHECK_NEAR(process_cpu_pct(8 * one_second, one_second, 8), 100.0, "8 核全占 = 100%");

  // 墙钟为 0（同一 tick 内两次采样）→ 0，不除零。
  CHECK_NEAR(process_cpu_pct(one_second, 0, 8), 0.0, "墙钟 0 不除零");
  // 核数 0 按 1 处理，与 normalize_logical_cores 同源。
  CHECK_NEAR(process_cpu_pct(one_second, one_second, 0), 100.0, "核数 0 按 1 核处理");
  // 上限钳制：多线程进程的 CPU 时间差可能超过墙钟的核数倍（采样抖动），不得出现 >100%。
  CHECK_NEAR(process_cpu_pct(10 * one_second, one_second, 1), 100.0, "超 100% 钳到 100%");
}

// ───────────────────────── Top-N ─────────────────────────

ProcessUsage proc(uint32_t pid, const char* name, double cpu, double mem, double gpu, bool gpu_valid) {
  ProcessUsage p;
  p.pid = pid;
  p.name = name;
  p.cpu_pct = cpu;
  p.mem_mb = mem;
  p.gpu_pct = gpu;
  p.gpu_valid = gpu_valid;
  return p;
}

void test_top_n_basic() {
  const std::vector<ProcessUsage> all = {
      proc(100, "a.exe", 10.0, 100.0, 0.0, false),
      proc(200, "b.exe", 30.0, 50.0, 0.0, false),
      proc(300, "c.exe", 20.0, 900.0, 0.0, false),
      proc(400, "d.exe", 5.0, 300.0, 0.0, false),
  };

  const auto by_cpu = top_n(all, 3, SortKey::Cpu);
  CHECK(by_cpu.size() == 3, "CPU Top3 数量");
  CHECK(by_cpu.size() == 3 && by_cpu[0].pid == 200 && by_cpu[1].pid == 300 && by_cpu[2].pid == 100,
        "CPU Top3 顺序 30/20/10");

  const auto by_mem = top_n(all, 3, SortKey::Memory);
  CHECK(by_mem.size() == 3 && by_mem[0].pid == 300 && by_mem[1].pid == 400 && by_mem[2].pid == 100,
        "内存 Top3 顺序 900/300/100");

  // n 大于元素数 → 返回全部且有序；n = 0 → 空。
  CHECK(top_n(all, 10, SortKey::Cpu).size() == all.size(), "n > size 返回全部");
  CHECK(top_n(all, 0, SortKey::Cpu).empty(), "n = 0 返回空");
  CHECK(top_n({}, 3, SortKey::Cpu).empty(), "空输入返回空");
  // 入参不得被改动（调用方可能持有原引用做 diff）。
  CHECK(all[0].pid == 100 && all.size() == 4, "Top-N 不修改入参");
}

void test_top_n_tie_break_and_pid_zero() {
  // 值相同时按 pid 升序兜底：否则同一秒的两次采样顺序可能不同，列表看起来在自己抖。
  const std::vector<ProcessUsage> tied = {
      proc(900, "z.exe", 20.0, 0.0, 0.0, false),
      proc(100, "y.exe", 20.0, 0.0, 0.0, false),
      proc(500, "x.exe", 20.0, 0.0, 0.0, false),
  };
  const auto out = top_n(tied, 3, SortKey::Cpu);
  CHECK(out.size() == 3 && out[0].pid == 100 && out[1].pid == 500 && out[2].pid == 900,
        "同值按 pid 升序（稳定、确定性）");

  // 0 号进程是「System Idle Process」，它长期霸占 CPU 榜第一且不可结束，必须排除。
  const std::vector<ProcessUsage> with_idle = {
      proc(0, "System Idle Process", 95.0, 0.0, 0.0, false),
      proc(4, "System", 3.0, 10.0, 0.0, false),
      proc(1000, "app.exe", 2.0, 20.0, 0.0, false),
  };
  const auto out2 = top_n(with_idle, 3, SortKey::Cpu);
  CHECK(out2.size() == 2, "排除 pid 0（Idle）");
  CHECK(!out2.empty() && out2[0].pid == 4, "pid 4（System）保留展示，是否可结束由强杀规则定");
}

void test_top_n_gpu_key() {
  // 按 GPU 排序时只保留真正拿到 GPU 数值的进程：否则在无 NVIDIA/AMD 的机器上
  // 会排出一串全 0 的「GPU Top3」，看起来像真的。
  const std::vector<ProcessUsage> all = {
      proc(100, "a.exe", 10.0, 100.0, 0.0, false),
      proc(200, "b.exe", 30.0, 50.0, 12.0, true),
      proc(300, "c.exe", 20.0, 900.0, 40.0, true),
  };
  const auto by_gpu = top_n(all, 3, SortKey::Gpu);
  CHECK(by_gpu.size() == 2 && by_gpu[0].pid == 300 && by_gpu[1].pid == 200, "GPU Top-N 只含 gpu_valid");
  const std::vector<ProcessUsage> none_valid = {
      proc(100, "a.exe", 10.0, 100.0, 0.0, false),
  };
  CHECK(top_n(none_valid, 3, SortKey::Gpu).empty(), "全部 gpu_valid=false 时 GPU Top-N 为空");
}

void test_top_n_overlay_and_cloud() {
  std::vector<ProcessUsage> all;
  for (uint32_t pid = 512; pid > 0; --pid) {
    all.push_back(proc(pid, "long-process-name.exe", pid % 10, 100.0, 10.0, true));
  }
  const auto overlay = top_n(all, kOverlayRowCount, SortKey::Cpu);
  CHECK(overlay.size() == 6 && overlay.front().pid == 9 && overlay.back().pid == 59,
        "悬浮条保留 CPU 前六，跨截断点同值仍按 PID 排序");
  CHECK(!overlay.empty() && overlay.front().name == "long-process-name.exe" &&
            overlay.front().gpu_valid && all.front().pid == 512,
        "只复制入榜记录时保留完整字段，不移动原进程表");
  std::vector<ProcessUsage> peaks;
  merge_cpu_peaks(peaks, overlay);
  merge_cpu_peaks(peaks, {proc(88, "spike.exe", 90, 100, 0, false),
                          proc(0, "Idle", 99, 100, 0, false)});
  merge_cpu_peaks(peaks, {proc(88, "spike.exe", 80, 200, 0, false)});
  CHECK(peaks.size() == 3 && peaks[0].cpu_pct == 90 && peaks[1].cpu_pct == 80 && peaks[2].pid == 9,
        "分钟榜保留跨拍峰值和同一 PID 的多次入榜，排除 Idle");
}

// ───────────────────────── 阈值与守卫判据 ─────────────────────────

SensorSample sample(bool has_cpu, int cpu_c, bool has_gpu, int gpu_c, bool has_fan, int fan) {
  SensorSample s;
  s.cpu_temp_valid = has_cpu;
  s.cpu_temp_c = cpu_c;
  s.gpu_temp_valid = has_gpu;
  s.gpu_temp_c = gpu_c;
  s.fan_valid = has_fan;
  s.fan_rpm = fan;
  return s;
}

void test_exceeded_metrics() {
  Thresholds t;  // 默认：CPU 80 / GPU 80 / 风扇 3000，守卫关闭
  const SensorSample hot = sample(true, 85, true, 85, true, 3500);

  CHECK(exceeded_metrics(hot, t, true) == kGuardNone, "守卫关闭时永不越线");

  t.guard_enabled = true;
  CHECK(exceeded_metrics(hot, t, false) == (kGuardGpuTemp | kGuardFan),
        "ACPI 未信任时 CPU 温度不参与，GPU 与风扇参与");

  Thresholds trusted = t;
  CHECK(exceeded_metrics(hot, trusted, true) == (kGuardCpuTemp | kGuardGpuTemp | kGuardFan),
        "ACPI 已信任时三项都参与");

  // 边界：等于阈值不算越线（80 度不是「超过 80」）。
  CHECK(exceeded_metrics(sample(false, 0, true, 80, false, 0), t, false) == kGuardNone,
        "等于阈值不越线");

  // 0 / 负数阈值 = 该项关闭（与项目「0 = 关闭」的既有语义一致）。
  Thresholds off = t;
  off.gpu_max_c = 0;
  off.fan_max_rpm = -1;
  CHECK(exceeded_metrics(sample(false, 0, true, 95, true, 9000), off, false) == kGuardNone,
        "阈值为 0/负数时该项关闭");

  // 传感器不可用时即使读数为 0 也不得判为越线（否则会凭空触发休眠）。
  CHECK(exceeded_metrics(sample(false, 0, false, 0, false, 0), t, true) == kGuardNone,
        "传感器不可用时不越线");
}

void test_describe_guard_metrics() {
  CHECK(describe_guard_metrics(kGuardNone).empty(), "无越线项 -> 空串");
  CHECK(describe_guard_metrics(kGuardGpuTemp) == "GPU 温度", "单项文案");
  CHECK(describe_guard_metrics(kGuardCpuTemp | kGuardGpuTemp) == "CPU 温度、GPU 温度", "两项用顿号连接");
  CHECK(describe_guard_metrics(kGuardCpuTemp | kGuardGpuTemp | kGuardFan) ==
            "CPU 温度、GPU 温度、风扇转速",
        "三项顺序固定（CPU -> GPU -> 风扇）");
}

// ───────────────────────── 去抖（越线确认 / 恢复确认） ─────────────────────────

void test_update_alert_raise_and_clear() {
  AlertDebounce d;
  const int64_t t0 = 1000000;

  CHECK(update_alert(d, true, t0, 60000, 30000) == AlertEdge::None, "首次越线先进入确认期");
  CHECK(update_alert(d, true, t0 + 59999, 60000, 30000) == AlertEdge::None, "确认期未满不发");
  CHECK(update_alert(d, true, t0 + 60000, 60000, 30000) == AlertEdge::Raised, "确认期满发 Raised");
  CHECK(d.breached, "Raised 后状态为已越线");
  CHECK(update_alert(d, true, t0 + 120000, 60000, 30000) == AlertEdge::None, "持续越线不重复发");

  CHECK(update_alert(d, false, t0 + 130000, 60000, 30000) == AlertEdge::None, "回落先进入恢复确认期");
  CHECK(update_alert(d, false, t0 + 159999, 60000, 30000) == AlertEdge::None, "恢复确认期未满不发");
  CHECK(update_alert(d, false, t0 + 160000, 60000, 30000) == AlertEdge::Cleared, "恢复确认期满发 Cleared");
  CHECK(!d.breached, "Cleared 后状态回到正常");
}

void test_update_alert_jitter_restarts_timer() {
  AlertDebounce d;
  const int64_t t0 = 1000000;
  // 抖动：越线 30s 后回落，再越线 —— 计时必须从零重来，不能被「累计」成一次越线。
  update_alert(d, true, t0, 60000, 30000);
  update_alert(d, false, t0 + 30000, 60000, 30000);
  CHECK(update_alert(d, true, t0 + 30001, 60000, 30000) == AlertEdge::None, "抖动后重新计时");
  CHECK(update_alert(d, true, t0 + 89999, 60000, 30000) == AlertEdge::None,
        "重新计时后 59998ms 仍不发（累计 89999 也不发）");
  CHECK(update_alert(d, true, t0 + 90001, 60000, 30000) == AlertEdge::Raised, "重新计时满 60s 才发");
}

void test_update_alert_zero_windows_and_clock_rollback() {
  AlertDebounce d;
  const int64_t t0 = 1000000;
  // 确认时长为 0 = 立即确认（不能要求「等下一拍」）。
  CHECK(update_alert(d, true, t0, 0, 0) == AlertEdge::Raised, "confirm=0 立即 Raised");
  CHECK(update_alert(d, false, t0 + 1, 0, 0) == AlertEdge::Cleared, "release=0 立即 Cleared");

  // 时钟回拨（NTP 校时 / 采样被系统休眠打断）：不得卡在 pending 里永不产生边沿。
  AlertDebounce d2;
  CHECK(update_alert(d2, true, t0, 60000, 30000) == AlertEdge::None, "回拨用例：先进入确认期");
  CHECK(update_alert(d2, true, t0 - 5000, 60000, 30000) == AlertEdge::None, "时钟回拨不产生边沿");
  CHECK(update_alert(d2, true, t0 - 5000 + 60000, 60000, 30000) == AlertEdge::Raised,
        "回拨后按新的起点重新计满");
}

void test_cooldown() {
  CHECK(cooldown_elapsed(0, 12345678, 1800000), "从未发过 -> 可以发");
  CHECK(cooldown_elapsed(1000, 1000 + 1800000, 1800000), "冷却期满 -> 可以发");
  CHECK(!cooldown_elapsed(1000, 1000 + 1799999, 1800000), "冷却期未满 -> 不发");
  CHECK(cooldown_elapsed(1000, 1000, 0), "冷却时长为 0 -> 总是可以发");
}

// ───────────────────────── ACPI 温度可信度 ─────────────────────────

void test_acpi_trust() {
  AcpiMemory m;
  const int64_t t0 = 1000000;
  CHECK(!acpi_trustworthy(m, t0), "从未观测 -> 不可信");

  acpi_observe(m, 45, t0);
  CHECK(m.has_value && m.last_c == 45, "观测后记录值");
  CHECK(acpi_trustworthy(m, t0), "刚观测到 -> 可信（观察期不足，先信）");
  CHECK(acpi_trustworthy(m, t0 + kAcpiConstantMs - 1), "恒定未满 5 分钟仍可信");

  // 恒定 5 分钟不变 = 典型占位值（桌面机热区常年报同一个数）→ 判为不可信。
  CHECK(!acpi_trustworthy(m, t0 + kAcpiConstantMs), "恒定满 5 分钟 -> 不可信");
  CHECK(!acpi_trustworthy(m, t0 + kAcpiConstantMs * 10), "持续恒定 -> 仍不可信");

  // 值一旦变化就重新计时。
  acpi_observe(m, 46, t0 + kAcpiConstantMs);
  CHECK(acpi_trustworthy(m, t0 + kAcpiConstantMs), "值变化当拍即可信");
  CHECK(acpi_trustworthy(m, t0 + kAcpiConstantMs * 2 - 1), "变化后未满 5 分钟可信");
  CHECK(!acpi_trustworthy(m, t0 + kAcpiConstantMs * 2), "变化后恒定满 5 分钟再次不可信");

  // 越界读数直接丢弃（保留上一拍的有效值，不覆盖成垃圾数）。
  AcpiMemory bad;
  acpi_observe(bad, -5, t0);
  CHECK(!bad.has_value, "低于下限的读数被丢弃");
  acpi_observe(bad, 200, t0);
  CHECK(!bad.has_value, "高于上限的读数被丢弃");
  acpi_observe(bad, 60, t0);
  acpi_observe(bad, 999, t0 + 1000);
  CHECK(bad.has_value && bad.last_c == 60, "越界读数不覆盖上一拍有效值");
}

void test_parse_int_in_range() {
  int out = -1;
  CHECK(parse_int_in_range("80", 0, 150, out) && out == 80, "正常整数");
  CHECK(parse_int_in_range("  80  ", 0, 150, out) && out == 80, "容忍首尾空白");
  CHECK(parse_int_in_range("0", 0, 150, out) && out == 0, "0 合法（= 该项关闭）");
  CHECK(parse_int_in_range("150", 0, 150, out) && out == 150, "取到上限");
  // 非法输入一律 false，且**不静默钳制**：静默改值会让用户以为自己设的生效了。
  CHECK(!parse_int_in_range("", 0, 150, out), "空串拒绝");
  CHECK(!parse_int_in_range("   ", 0, 150, out), "全空白拒绝");
  CHECK(!parse_int_in_range("151", 0, 150, out), "超上限拒绝（不钳制）");
  CHECK(!parse_int_in_range("-1", 0, 150, out), "负数拒绝");
  CHECK(!parse_int_in_range("8.5", 0, 150, out), "小数拒绝");
  CHECK(!parse_int_in_range("80C", 0, 150, out), "带单位后缀拒绝");
  CHECK(!parse_int_in_range("99999999999999999999", 0, 150, out), "超长数字拒绝且不溢出");

  // 归一：只用于读配置这条路（手改坏值不该让程序起不来）。
  CHECK(normalize_temp_limit(-5) == 0, "温度阈值负值归一为 0");
  CHECK(normalize_temp_limit(999) == kMaxTempLimitC, "温度阈值超上限归一");
  CHECK(normalize_temp_limit(80) == 80, "温度阈值正常值原样");
  CHECK(normalize_fan_limit(-1) == 0, "风扇阈值负值归一为 0");
  CHECK(normalize_fan_limit(999999) == kMaxFanLimitRpm, "风扇阈值超上限归一");
  CHECK(normalize_fan_limit(3000) == 3000, "风扇阈值正常值原样");
}

void test_acpi_raw_conversion() {
  int celsius = 0;
  // 规范口径：开尔文的十分之一。45℃ = 318.15K → 3181 / 3182。
  CHECK(acpi_celsius_from_raw(3181, celsius) && celsius == 45, "0.1K 口径 3181 -> 45℃");
  CHECK(acpi_celsius_from_raw(3182, celsius) && celsius == 45, "0.1K 口径 3182 -> 45℃");
  // 现实中的驱动 bug 口径：摄氏度的十分之一。按规范换算会得到 -228℃ 这种一眼假的数。
  CHECK(acpi_celsius_from_raw(450, celsius) && celsius == 45, "0.1℃ 口径 450 -> 45℃");
  // 两条口径都不合理 → false（宁可不显示，也不给假温度去驱动强制休眠）。
  CHECK(!acpi_celsius_from_raw(0, celsius), "0 两条口径都不合理 -> false");
  CHECK(!acpi_celsius_from_raw(-100, celsius), "负值 -> false");
  CHECK(!acpi_celsius_from_raw(99999, celsius), "离谱大值 -> false");
}

void test_sample_aggregate() {
  using metrics_math::SampleAggregate;
  using metrics_math::SensorSample;

  // 一分钟整：CPU 与内存每秒都读到；GPU 占用只在第 1 秒读到一次（模拟 AMD/Intel
  // 机器上没有 GPU 后端）。旧实现只有一个 count，会用 60 当分母 → 80/60 = 1.3%，
  // 比真实值低一个量级，且曲线和界面上都看不出异常。
  SampleAggregate agg;
  for (int i = 0; i < 60; ++i) {
    SensorSample s;
    s.cpu_pct_valid = true;
    s.cpu_pct = 30.0;
    s.mem_pct_valid = true;
    s.mem_pct = 60.0;
    if (i == 0) {
      s.gpu_pct_valid = true;
      s.gpu_pct = 80.0;
    }
    if (i == 30) {
      s.gpu_temp_valid = true;
      s.gpu_temp_c = 92;
    }
    if (i == 10) {
      s.gpu_temp_valid = true;
      s.gpu_temp_c = 71;
    }
    metrics_math::aggregate_add(agg, s);
  }
  CHECK(agg.count == 60, "60 拍全部计入");
  CHECK(agg.cpu_n == 60, "CPU 60 拍有效");
  CHECK(agg.mem_n == 60, "内存 60 拍有效");
  CHECK(agg.gpu_n == 1, "GPU 只有 1 拍有效");
  // 关键断言：GPU 平均必须等于那唯一一次读到的值，而不是被 60 稀释。
  const metrics_math::CloudSampleFields f = metrics_math::aggregate_to_fields(agg, 1791973440000);
  CHECK(f.cpu_pct_valid && f.cpu_pct == 30.0, "CPU 平均 30");
  CHECK(f.mem_pct_valid && f.mem_pct == 60.0, "内存平均 60");
  CHECK(f.gpu_pct_valid && f.gpu_pct == 80.0, "GPU 平均必须等于唯一读数 80（不得被 count 稀释）");
  // 温度取峰值：92 而不是平均值 81.5。
  CHECK(f.gpu_temp_valid && f.gpu_temp_c == 92, "GPU 温度取峰值 92");
  // 一分钟内一次都没读到的项必须标记为不可用，而不是填 0。
  CHECK(!f.cpu_temp_valid, "CPU 温度一分钟未读到 → valid=false");
  CHECK(!f.fan_valid, "风扇一分钟未读到 → valid=false");

  // 全空聚合：任何字段都不得变成 valid（否则服务端会收到 0 而不是 null）。
  SampleAggregate empty;
  const metrics_math::CloudSampleFields ef = metrics_math::aggregate_to_fields(empty, 0);
  CHECK(!ef.cpu_pct_valid && !ef.gpu_pct_valid && !ef.gpu_temp_valid && !ef.fan_valid,
        "空聚合全部字段不可用");
  CHECK(ef.ts_ms == 0, "时间戳原样带出");

  // 榜单截断：超出 limit 的丢掉（服务端也会截到 8 条，两边各截一次）。
  metrics_math::CloudSampleFields with_top;
  std::vector<metrics_math::ProcessUsage> rows;
  for (int i = 0; i < 10; ++i) {
    metrics_math::ProcessUsage p;
    p.pid = static_cast<uint32_t>(100 + i);
    p.name = "p" + std::to_string(i);
    rows.push_back(p);
  }
  metrics_math::append_top_rows(with_top, rows, metrics_math::kTopCount);
  CHECK(with_top.top.size() == metrics_math::kTopCount, "榜单截到前三");
  CHECK(with_top.top.front().pid == 100, "保留顺序（前端已按占用排好序，这里不得重排）");
  metrics_math::append_top_rows(with_top, rows, 0);
  CHECK(with_top.top.empty(), "limit=0 时清空");
}

// ───────────────────────── 云端聚合（1s 采样 → 60s 一条） ─────────────────────────

// 就绪判定与基本平均/峰值。与 test_sample_aggregate 分开：那个专门钉「分母必须用
// 该字段自己的有效样本数」，这里只关心 count 与 ready 的语义。
void test_aggregate_readiness() {
  SampleAggregate agg;
  CHECK(!aggregate_ready(agg, 60), "空聚合不算就绪");
  CHECK(aggregate_ready(agg, 0), "期望 0 条时视为就绪（不阻塞）");

  SensorSample a;
  a.cpu_pct_valid = true;
  a.cpu_pct = 10;
  a.mem_pct_valid = true;
  a.mem_pct = 50;
  a.gpu_temp_valid = true;
  a.gpu_temp_c = 70;
  a.fan_valid = true;
  a.fan_rpm = 2000;
  SensorSample b = a;
  b.cpu_pct = 30;
  b.gpu_temp_c = 85;
  b.fan_rpm = 3200;

  aggregate_add(agg, a);
  aggregate_add(agg, b);
  CHECK(agg.count == 2, "样本计数");
  CHECK_NEAR(agg.cpu_sum / agg.count, 20.0, "CPU 取平均");
  CHECK_NEAR(agg.mem_sum / agg.count, 50.0, "内存取平均");
  // 温度与风扇取**峰值**：平均值会把「一瞬间烧到 90 度」摊平，历史曲线就失去意义。
  CHECK(agg.gpu_temp_max == 85, "GPU 温度取峰值");
  CHECK(agg.fan_max == 3200, "风扇取峰值");
  CHECK(aggregate_ready(agg, 2), "达到期望条数即就绪");

  // 无效样本不参与（避免把「读不到」当成 0 拉低平均）。
  SampleAggregate agg2;
  SensorSample invalid;
  aggregate_add(agg2, invalid);
  CHECK(agg2.count == 0, "全无效样本不计入计数");
}

// ───────────────────────── 格式化 ─────────────────────────

void test_format() {
  CHECK(format_percent(23.44) == "23.4%", "百分比保留一位");
  CHECK(format_percent(0.0) == "0.0%", "百分比 0");
  CHECK(format_percent(100.0) == "100.0%", "百分比 100");

  CHECK(format_memory(1420.0) == "1.4 GB", "大于等于 1GB 用 GB");
  CHECK(format_memory(2048.0) == "2.0 GB", "整 2GB 保留一位小数");
  CHECK(format_memory(512.0) == "512 MB", "小于 1GB 用 MB");
  CHECK(format_memory(1023.0) == "1023 MB", "1GB 以下临界值仍用 MB");
  CHECK(format_memory(0.0) == "0 MB", "内存 0");

  CHECK(format_rpm(3210) == "3210 RPM", "转速格式");
  CHECK(format_temp(false, 0) == "--", "温度不可用显示 --（不给假数字）");
  CHECK(format_temp(true, 74) == "74 °C", "温度格式");
}

void test_backend_mapping() {
  CHECK(std::string(backend_name(Backend::Nvml)) == "nvml", "NVML 键名");
  CHECK(std::string(backend_name(Backend::Adlx)) == "adlx", "ADLX 键名");
  CHECK(std::string(backend_name(Backend::None)) == "none", "无后端键名");
  CHECK(backend_from_key("nvml") == Backend::Nvml, "键名反解 nvml");
  CHECK(backend_from_key("adlx") == Backend::Adlx, "键名反解 adlx");
  CHECK(backend_from_key("NVML") == Backend::Nvml, "键名反解大小写不敏感");
  CHECK(backend_from_key("") == Backend::None, "空键名 -> none");
  CHECK(backend_from_key("something-else") == Backend::None, "未知键名 -> none");
  CHECK(std::string(backend_display(Backend::Nvml)) == "NVIDIA NVML", "NVML 展示名");
  CHECK(std::string(backend_display(Backend::Adlx)) == "AMD ADLX", "ADLX 展示名");
  CHECK(std::string(backend_display(Backend::None)) == "无", "无后端展示名");
}

// ───────────────────────── 配置项解析 ─────────────────────────

void test_action_and_notify_sec() {
  CHECK(guard_action_from_key("sleep") == GuardAction::Sleep, "sleep 解析");
  CHECK(guard_action_from_key("hibernate") == GuardAction::Hibernate, "hibernate 解析");
  CHECK(guard_action_from_key("HIBERNATE") == GuardAction::Hibernate, "大小写不敏感");
  // 默认选休眠：本工具的名字就是 dormouse，且防过热场景下休眠比睡眠更彻底。
  CHECK(guard_action_from_key("") == GuardAction::Hibernate, "空值默认休眠");
  CHECK(guard_action_from_key("nonsense") == GuardAction::Hibernate, "未知值默认休眠");
  CHECK(std::string(guard_action_key(GuardAction::Sleep)) == "sleep", "sleep 键名");
  CHECK(std::string(guard_action_key(GuardAction::Hibernate)) == "hibernate", "hibernate 键名");

  CHECK(normalize_notify_sec(30) == 30, "通知时长原样");
  CHECK(normalize_notify_sec(0) == kMinNotifySec, "0 钳到下限（关闭由 guard_enabled 负责）");
  CHECK(normalize_notify_sec(-10) == kMinNotifySec, "负值钳到下限");
  CHECK(normalize_notify_sec(99999) == kMaxNotifySec, "超上限钳到上限");
}

// 「采集系统性能数据」总开关：关掉后即使页面可见 / 守卫要读数也不能再采样 ——
// 否则页面读数照样每拍刷新（用户报的「关了还显示各种数据」）。
void test_sampling_wanted() {
  const auto off = sampling_plan(false, {.page = true, .guard = true, .overlay = true,
                                         .taskbar_tip = true, .cloud = true});
  CHECK(!off.active() && !off.processes() && !off.cloud && off.cpu_count() == 0,
        "总开关关闭时所有消费者都不能拉起采样");
  CHECK(!sampling_plan(false, {}).active(), "总开关关掉 → 什么都不采");
  CHECK(!sampling_plan(true, {}).active(), "离线空闲且总开关打开 → 不启动采样");
  const auto guard = sampling_plan(true, {.guard = true});
  CHECK(guard.active() && !guard.processes() && guard.cpu_count() == 0 && !guard.cloud,
        "仅高温守卫时采传感器，跳过进程和云聚合");
  const auto page = sampling_plan(true, {.page = true});
  CHECK(page.active() && page.processes() && page.cpu_count() == kTopCount && !page.cloud,
        "离线页面可见时采进程前三，不开云聚合");
  const auto overlay = sampling_plan(true, {.overlay = true});
  CHECK(overlay.active() && overlay.processes() && overlay.cpu_count() == 6 && !overlay.cloud,
        "主窗口隐藏时悬浮条仍有六行数据");
  const auto tip = sampling_plan(true, {.taskbar_tip = true});
  CHECK(tip.active() && tip.processes() && tip.cpu_count() == 0 && !tip.cloud,
        "任务栏提示单独使用时保留全表，无需计算榜单");
  const auto cloud = sampling_plan(true, {.cloud = true});
  CHECK(cloud.active() && cloud.processes() && cloud.cpu_count() == kTopCount && cloud.cloud,
        "远控单独活跃时仍采 CPU 前三供历史使用");
  const auto shared = sampling_plan(true, {.page = true, .overlay = true, .cloud = true});
  CHECK(shared.cpu_count() == 6 && shared.page && shared.cloud,
        "页面、悬浮条和远控共用一次 CPU 排名");
}

}  // namespace

int main() {
  test_normalize_logical_cores();
  test_system_cpu_pct();
  test_process_cpu_pct();
  test_top_n_basic();
  test_top_n_tie_break_and_pid_zero();
  test_top_n_gpu_key();
  test_top_n_overlay_and_cloud();
  test_exceeded_metrics();
  test_describe_guard_metrics();
  test_update_alert_raise_and_clear();
  test_update_alert_jitter_restarts_timer();
  test_update_alert_zero_windows_and_clock_rollback();
  test_cooldown();
  test_acpi_trust();
  test_acpi_raw_conversion();
  test_parse_int_in_range();
  test_sample_aggregate();
  test_format();
  test_backend_mapping();
  test_action_and_notify_sec();
  test_sampling_wanted();

  if (g_fail == 0) {
    std::printf("\n[test_metrics_math] ALL PASS\n");
    return 0;
  }
  std::printf("\n[test_metrics_math] %d FAILED\n", g_fail);
  return 1;
}
