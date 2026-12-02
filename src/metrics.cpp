#include "metrics.h"

#include <windows.h>

// tlhelp32：进程枚举（与 program_control.cpp 同一套快照 API）。
#include <tlhelp32.h>

#include <psapi.h>

#include <cstdint>
#include <unordered_map>
#include <utility>

#include "metrics_acpi_temp.h"
#include "metrics_backend_gpu.h"
#include "power.h"

namespace metrics {

namespace {

// ACPI 热区温度的查询节流。它是 WMI 查询（每次都要 ConnectServer，量级到毫秒~几十毫秒），
// 而系统读数每秒才拍一次 —— 每拍都查等于白花四倍开销，且热区温度的变化本来就慢。
constexpr int64_t kAcpiPollMs = 3000;
// 最近一次 ACPI 读取成功后，这个窗口内都继续展示同一个值（避免 3 秒节流导致读数闪烁）。
constexpr int64_t kAcpiHoldMs = kAcpiPollMs * 3;

uint64_t filetime_to_u64(const FILETIME& value) {
  ULARGE_INTEGER combined;
  combined.LowPart = value.dwLowDateTime;
  combined.HighPart = value.dwHighDateTime;
  return combined.QuadPart;
}

// 当前系统时间的 100ns 计数：与 FILETIME 同单位，因此可以直接和进程 CPU 时间求比值。
int64_t system_time_ticks() {
  FILETIME now{};
  GetSystemTimeAsFileTime(&now);
  return static_cast<int64_t>(filetime_to_u64(now));
}

std::string narrow(const wchar_t* text) {
  if (text == nullptr) return {};
  const int length = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
  if (length <= 1) return {};
  std::string out(static_cast<size_t>(length), '\0');
  WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), length, nullptr, nullptr);
  out.resize(static_cast<size_t>(length - 1));
  return out;
}

}  // namespace

bool process_alive(uint32_t pid) {
  if (pid == 0) return false;
  // SYNCHRONIZE 是能拿到「等它退出」这一能力的最低权限；对系统进程也会失败，
  // 那次失败按「不在运行」处理 —— 我们本来就不会去结束它们（黑名单先拦一道）。
  HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
  if (process == nullptr) return false;
  const bool alive = WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
  CloseHandle(process);
  return alive;
}

bool query_process(uint32_t pid, std::string& name, std::string& path) {
  name.clear();
  path.clear();
  if (pid == 0) return false;
  HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
  if (process == nullptr) return false;

  wchar_t buffer[MAX_PATH * 2] = {0};
  DWORD length = static_cast<DWORD>(std::size(buffer));
  if (QueryFullProcessImageNameW(process, 0, buffer, &length)) {
    path = narrow(buffer);
    // 名字取路径末段：与 CreateToolhelp32Snapshot 的 szExeFile 同口径
    // （Toolhelp 给的就是文件名，不是全路径），否则两处比对必然不相等。
    const size_t slash = path.find_last_of("\\/");
    name = slash == std::string::npos ? path : path.substr(slash + 1);
  }
  CloseHandle(process);
  return !name.empty();
}

struct Collector::Impl {
  // GPU 后端（惰性探测一次）。
  bool gpu_probed = false;
  std::unique_ptr<gpu::Backend> gpu;
  std::string gpu_reason;

  // ACPI 热区温度（带节流与可信度记忆）。
  bool acpi_probed = false;
  int64_t acpi_last_poll_ms = 0;
  int64_t acpi_last_ok_ms = 0;
  std::string acpi_reason;
  metrics_math::AcpiMemory acpi_memory;

  unsigned logical_cores = 1;

  // 系统级 CPU 增量基线。
  bool has_system_baseline = false;
  uint64_t last_idle = 0;
  uint64_t last_kernel = 0;
  uint64_t last_user = 0;

  // 进程级 CPU 增量基线（pid → 累计 CPU 时间，100ns）。
  bool has_process_baseline = false;
  int64_t last_process_wall_ticks = 0;
  std::unordered_map<uint32_t, uint64_t> last_process_cpu;
  std::unordered_map<uint32_t, uint64_t> current_process_cpu;

  int unreadable = 0;
};

Collector::Collector() : impl_(new Impl()) {
  SYSTEM_INFO info{};
  GetNativeSystemInfo(&info);
  impl_->logical_cores = metrics_math::normalize_logical_cores(info.dwNumberOfProcessors);
}

Collector::~Collector() = default;

unsigned Collector::logical_cores() const { return impl_->logical_cores; }

metrics_math::Backend Collector::gpu_backend() const {
  return impl_->gpu ? impl_->gpu->kind() : metrics_math::Backend::None;
}

std::string Collector::gpu_unavailable_reason() const { return impl_->gpu_reason; }

std::string Collector::cpu_temp_unavailable_reason() const { return impl_->acpi_reason; }

int Collector::last_unreadable_processes() const { return impl_->unreadable; }

metrics_math::SensorSample Collector::sample() {
  Impl& impl = *impl_;
  metrics_math::SensorSample out;

  // 核数每拍重读：极少数场景（热插拔 CPU、容器配额变化）会变，而口径换算全靠它。
  SYSTEM_INFO info{};
  GetNativeSystemInfo(&info);
  impl.logical_cores = metrics_math::normalize_logical_cores(info.dwNumberOfProcessors);

  // GPU 后端惰性探测：只探测一次。装没装显卡都不会变化，重复 LoadLibrary 没有意义。
  if (!impl.gpu_probed) {
    impl.gpu_probed = true;
    impl.gpu = gpu::detect(&impl.gpu_reason);
    if (impl.gpu) impl.gpu_reason.clear();
  }

  // ── CPU：两次 GetSystemTimes 求增量 ──
  FILETIME idle{};
  FILETIME kernel{};
  FILETIME user{};
  if (GetSystemTimes(&idle, &kernel, &user)) {
    const uint64_t now_idle = filetime_to_u64(idle);
    const uint64_t now_kernel = filetime_to_u64(kernel);
    const uint64_t now_user = filetime_to_u64(user);
    if (impl.has_system_baseline && now_idle >= impl.last_idle && now_kernel >= impl.last_kernel &&
        now_user >= impl.last_user) {
      out.cpu_pct = metrics_math::system_cpu_pct(now_idle - impl.last_idle,
                                                now_kernel - impl.last_kernel,
                                                now_user - impl.last_user);
      out.cpu_pct_valid = true;
    }
    impl.last_idle = now_idle;
    impl.last_kernel = now_kernel;
    impl.last_user = now_user;
    impl.has_system_baseline = true;
  }

  // ── 内存 ──
  MEMORYSTATUSEX memory{};
  memory.dwLength = sizeof(memory);
  if (GlobalMemoryStatusEx(&memory) && memory.ullTotalPhys > 0) {
    out.mem_pct = 100.0 * (1.0 - static_cast<double>(memory.ullAvailPhys) /
                                     static_cast<double>(memory.ullTotalPhys));
    out.mem_pct_valid = true;
  }

  // ── GPU（占用 / 温度 / 风扇）──
  if (impl.gpu) {
    gpu::Reading reading;
    if (impl.gpu->read(reading)) {
      out.backend = impl.gpu->kind();
      out.gpu_pct_valid = reading.utilization_valid;
      out.gpu_pct = reading.utilization_pct;
      out.gpu_temp_valid = reading.temp_valid;
      out.gpu_temp_c = reading.temp_c;
      out.fan_valid = reading.fan_rpm_valid;
      out.fan_rpm = reading.fan_rpm;
      out.fan_percent_valid = reading.fan_percent_valid;
      out.fan_percent = reading.fan_percent;
    }
  }

  // ── ACPI 热区温度（节流查询；只展示，是否参与守卫由用户显式开关决定）──
  const int64_t now_ms = power::now_epoch_ms();
  if (!impl.acpi_probed || now_ms - impl.acpi_last_poll_ms >= kAcpiPollMs) {
    impl.acpi_probed = true;
    impl.acpi_last_poll_ms = now_ms;
    const acpi_temp::Reading reading = acpi_temp::read();
    if (reading.valid) {
      metrics_math::acpi_observe(impl.acpi_memory, reading.celsius, now_ms);
      impl.acpi_last_ok_ms = now_ms;
      impl.acpi_reason.clear();
    } else {
      impl.acpi_reason = reading.unavailable_reason;
    }
  }
  if (impl.acpi_memory.has_value && now_ms - impl.acpi_last_ok_ms <= kAcpiHoldMs) {
    out.cpu_temp_valid = true;
    out.cpu_temp_c = impl.acpi_memory.last_c;
    out.cpu_temp_trusted = metrics_math::acpi_trustworthy(impl.acpi_memory, now_ms);
  }

  // ── 降级原因：界面直接显示这段文案，不自己拼 ──
  std::string reason;
  const auto add = [&reason](const std::string& part) {
    if (part.empty()) return;
    if (!reason.empty()) reason += "；";
    reason += part;
  };
  if (!impl.gpu) {
    add(impl.gpu_reason.empty() ? std::string("未检测到可用的 GPU 采集后端") : impl.gpu_reason);
  } else {
    if (!out.gpu_temp_valid) add("当前显卡/驱动不支持读取 GPU 温度");
    if (!out.fan_valid) {
      add(out.fan_percent_valid ? std::string("该驱动只提供风扇百分比，读不到 RPM（需 NVIDIA 驱动 565+）")
                                : std::string("读不到风扇转速（可能为被动散热）"));
    }
  }
  if (!out.cpu_temp_valid) {
    add(impl.acpi_reason.empty() ? std::string("CPU 温度不可用") : impl.acpi_reason);
  }
  out.unavailable_reason = reason;
  return out;
}

std::vector<metrics_math::ProcessUsage> Collector::sample_processes(bool with_gpu) {
  Impl& impl = *impl_;
  std::vector<metrics_math::ProcessUsage> out;
  impl.unreadable = 0;

  // 墙钟增量（100ns）：进程 CPU 占用 = 进程 CPU 时间增量 / 墙钟增量 / 核数。
  const int64_t wall_now = system_time_ticks();
  uint64_t wall_delta = 0;
  if (impl.has_process_baseline && wall_now > impl.last_process_wall_ticks) {
    wall_delta = static_cast<uint64_t>(wall_now - impl.last_process_wall_ticks);
  }
  impl.last_process_wall_ticks = wall_now;
  impl.has_process_baseline = true;
  impl.current_process_cpu.clear();

  HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snapshot == INVALID_HANDLE_VALUE) return out;

  PROCESSENTRY32W entry{};
  entry.dwSize = sizeof(entry);
  if (Process32FirstW(snapshot, &entry)) {
    do {
      if (entry.th32ProcessID == 0) continue;  // Idle 进程由 top_n 统一排除，这里也跳过

      metrics_math::ProcessUsage usage;
      usage.pid = entry.th32ProcessID;
      usage.name = narrow(entry.szExeFile);

      // PROCESS_QUERY_LIMITED_INFORMATION 是能拿到 GetProcessTimes / GetProcessMemoryInfo
      // 的最低权限；对**更高完整性级别**的进程（管理员运行的程序、杀软）仍会失败 ——
      // 此时计入 unreadable 由界面如实说明，绝不显示 0 冒充「没占用」。
      HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, usage.pid);
      if (process == nullptr) {
        ++impl.unreadable;
      } else {
        PROCESS_MEMORY_COUNTERS_EX counters{};
        counters.cb = sizeof(counters);
        if (GetProcessMemoryInfo(process, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters),
                                 sizeof(counters))) {
          // 工作集口径（与任务管理器的「内存」列同量级，但不含共享内存的细分差异）。
          usage.mem_mb = static_cast<double>(counters.WorkingSetSize) / (1024.0 * 1024.0);
        }
        FILETIME creation{};
        FILETIME exit{};
        FILETIME kernel{};
        FILETIME user{};
        if (GetProcessTimes(process, &creation, &exit, &kernel, &user)) {
          const uint64_t total = filetime_to_u64(kernel) + filetime_to_u64(user);
          impl.current_process_cpu[usage.pid] = total;
          const auto previous = impl.last_process_cpu.find(usage.pid);
          if (previous != impl.last_process_cpu.end() && total >= previous->second && wall_delta > 0) {
            usage.cpu_pct = metrics_math::process_cpu_pct(total - previous->second, wall_delta,
                                                          impl.logical_cores);
          }
        }
        CloseHandle(process);
      }
      out.push_back(usage);
    } while (Process32NextW(snapshot, &entry));
  }
  CloseHandle(snapshot);

  // 基线交换：新表只含本拍仍然活着的进程，自然完成僵尸 pid 的回收。
  impl.last_process_cpu.swap(impl.current_process_cpu);

  if (with_gpu && impl.gpu) {
    std::vector<gpu::ProcessUtilization> samples;
    if (impl.gpu->read_processes(samples)) {
      std::unordered_map<uint32_t, double> by_pid;
      by_pid.reserve(samples.size());
      for (const auto& item : samples) by_pid[item.pid] = item.utilization_pct;
      for (auto& usage : out) {
        const auto found = by_pid.find(usage.pid);
        if (found != by_pid.end()) {
          usage.gpu_pct = found->second;
          usage.gpu_valid = true;
        }
      }
    }
  }

  return out;
}

}  // namespace metrics
