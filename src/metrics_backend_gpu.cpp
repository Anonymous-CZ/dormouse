#include "metrics_backend_gpu.h"

#include <windows.h>

#include <cstring>
#include <unordered_map>

namespace metrics {
namespace gpu {

namespace {

// ───────────────────────── NVML 手写声明 ─────────────────────────
//
// 刻意不 include nvml.h：工程里没有厂商 SDK（也不打算让构建依赖它），
// 因此这里按公开头文件逐字声明用到的常量、结构与原型。
// 只有函数指针签名与结构体布局正确，运行时调用才成立 —— 每处都标了来源与约束。

using NvmlReturn = int;
using NvmlDevice = void*;

constexpr NvmlReturn kNvmlSuccess = 0;
constexpr NvmlReturn kNvmlErrorInsufficientSize = 7;
constexpr unsigned int kNvmlTemperatureGpu = 0;

struct Utilization {
  unsigned int gpu = 0;
  unsigned int memory = 0;
};

// nvmlProcessUtilizationSample_t（nvml.h）：
//   pid / timeStamp(us) / smUtil / memUtil / encUtil / decUtil
// 4 + 4(对齐填充) + 8 + 4*4 = 32 字节。
struct ProcessSample {
  unsigned int pid;
  unsigned long long time_stamp;
  unsigned int sm_util;
  unsigned int mem_util;
  unsigned int enc_util;
  unsigned int dec_util;
};
static_assert(sizeof(ProcessSample) == 32, "nvmlProcessUtilizationSample_t 的布局必须是 32 字节");

using InitFn = NvmlReturn (*)();
using ShutdownFn = NvmlReturn (*)();
using DeviceCountFn = NvmlReturn (*)(unsigned int*);
using HandleByIndexFn = NvmlReturn (*)(unsigned int, NvmlDevice*);
using UtilizationFn = NvmlReturn (*)(NvmlDevice, Utilization*);
using TemperatureFn = NvmlReturn (*)(NvmlDevice, int, unsigned int*);
using FanSpeedFn = NvmlReturn (*)(NvmlDevice, unsigned int*);
using FanSpeedV2Fn = NvmlReturn (*)(NvmlDevice, unsigned int, unsigned int*);
using FanSpeedRpmFn = NvmlReturn (*)(NvmlDevice, unsigned int, unsigned int*);
using NumFansFn = NvmlReturn (*)(NvmlDevice, unsigned int*);
using ProcessUtilizationFn = NvmlReturn (*)(NvmlDevice, void*, unsigned int*, unsigned long long);

// 每进程采样的缓冲槽位。上面的 static_assert 只保证**我们**按 32 字节解读，而写入方是驱动：
// NVML 只在**条数**维度做边界检查（返回 INSUFFICIENT_SIZE），不校验字节数，万一新版
// nvmlProcessUtilizationSample_t 变长，多出来的字节会越过我们声明的长度写进堆里。
// 按 64 字节/条留余量可以彻底规避这件事（代价是每拍几 KB 内存）。
constexpr size_t kSampleStride = 64;
constexpr unsigned int kInitialSampleCapacity = 1024;
constexpr unsigned int kMaxFans = 16;

template <typename T>
bool resolve(HMODULE module, const char* name, T& fn) {
  fn = reinterpret_cast<T>(GetProcAddress(module, name));
  return fn != nullptr;
}

// ───────────────────────── NVML 后端 ─────────────────────────

class NvmlBackend final : public Backend {
 public:
  // 接管 module 的所有权（无论成功失败都会在析构里 FreeLibrary）。
  static std::unique_ptr<NvmlBackend> create(HMODULE module) {
    std::unique_ptr<NvmlBackend> backend(new NvmlBackend(module));
    if (!backend->resolve_api()) return nullptr;
    return backend;
  }

  ~NvmlBackend() override {
    if (initialized_ && api_.shutdown) api_.shutdown();
    if (module_) FreeLibrary(module_);
  }
  NvmlBackend(const NvmlBackend&) = delete;
  NvmlBackend& operator=(const NvmlBackend&) = delete;

  // 由 detect() 调用。失败表示驱动装了但没起来（例如驱动刚被禁用）。
  bool initialize() {
    if (initialized_) return true;
    if (!api_.init || api_.init() != kNvmlSuccess) return false;
    initialized_ = true;
    return true;
  }

  metrics_math::Backend kind() const override { return metrics_math::Backend::Nvml; }

  bool read(Reading& out) override {
    const auto& devices = ensure_devices();
    if (devices.empty()) return false;

    bool any = false;
    for (NvmlDevice device : devices) {
      Utilization utilization{};
      if (api_.utilization_rates && api_.utilization_rates(device, &utilization) == kNvmlSuccess) {
        const double pct = static_cast<double>(utilization.gpu);
        if (!out.utilization_valid || pct > out.utilization_pct) {
          out.utilization_pct = pct > 100.0 ? 100.0 : pct;
          out.utilization_valid = true;
        }
        any = true;
      }

      unsigned int temp = 0;
      if (api_.temperature &&
          api_.temperature(device, static_cast<int>(kNvmlTemperatureGpu), &temp) == kNvmlSuccess) {
        const int value = static_cast<int>(temp);
        if (!out.temp_valid || value > out.temp_c) {
          out.temp_c = value;
          out.temp_valid = true;
        }
        any = true;
      }

      if (read_fans(device, out)) any = true;
    }
    return any;
  }

  bool read_processes(std::vector<ProcessUtilization>& out) override {
    out.clear();
    const auto& devices = ensure_devices();
    if (devices.empty() || !api_.process_utilization) return false;

    std::unordered_map<uint32_t, double> by_pid;
    bool any_device_ok = false;

    for (size_t index = 0; index < devices.size(); ++index) {
      std::vector<unsigned char> buffer(static_cast<size_t>(kInitialSampleCapacity) * kSampleStride);
      unsigned int capacity = kInitialSampleCapacity;
      const unsigned long long since = last_process_timestamp_[index];

      NvmlReturn result = api_.process_utilization(devices[index], buffer.data(), &capacity, since);
      if (result == kNvmlErrorInsufficientSize) {
        // 驱动把所需条数写回 capacity，按它扩容重试一次即可（此时不会写坏任何数据）。
        buffer.assign(static_cast<size_t>(capacity) * kSampleStride, 0);
        unsigned int retry = capacity;
        result = api_.process_utilization(devices[index], buffer.data(), &retry, since);
        capacity = retry;
      }
      if (result != kNvmlSuccess) continue;  // 该卡不支持 / 权限不足：不影响其它卡
      any_device_ok = true;

      unsigned long long newest = since;
      for (unsigned int i = 0; i < capacity; ++i) {
        ProcessSample sample{};
        // 用 memcpy 而不是强制类型转换：驱动写入的是字节，按 POD 逐字节拷出来读是明确行为。
        std::memcpy(&sample, buffer.data() + static_cast<size_t>(i) * kSampleStride, sizeof(sample));
        if (sample.time_stamp > newest) newest = sample.time_stamp;
        const double pct = sample.sm_util > 100 ? 100.0 : static_cast<double>(sample.sm_util);
        const auto it = by_pid.find(sample.pid);
        // 同一 pid 在同一块卡上可能出现多条（不同引擎）：取最大而不是累加 ——
        // 累加会轻易算出 300% 这种不存在的占用率。
        if (it == by_pid.end() || pct > it->second) by_pid[sample.pid] = pct;
      }
      // 时间戳只在成功后推进：失败时保留原值，下一拍仍从同一个起点取增量。
      last_process_timestamp_[index] = newest;
    }

    if (!any_device_ok) return false;
    out.reserve(by_pid.size());
    for (const auto& entry : by_pid) {
      ProcessUtilization item;
      item.pid = entry.first;
      item.utilization_pct = entry.second;
      out.push_back(item);
    }
    return true;
  }

 private:
  explicit NvmlBackend(HMODULE module) : module_(module) {}

  // 必需项缺失就没有可用后端；可选项缺失只影响对应指标（逐项 valid 的语义）。
  bool resolve_api() {
    const bool has_init =
        resolve(module_, "nvmlInit_v2", api_.init) || resolve(module_, "nvmlInit", api_.init);
    const bool has_shutdown = resolve(module_, "nvmlShutdown", api_.shutdown);
    const bool has_count = resolve(module_, "nvmlDeviceGetCount_v2", api_.device_count) ||
                           resolve(module_, "nvmlDeviceGetCount", api_.device_count);
    const bool has_handle =
        resolve(module_, "nvmlDeviceGetHandleByIndex_v2", api_.handle_by_index) ||
        resolve(module_, "nvmlDeviceGetHandleByIndex", api_.handle_by_index);
    if (!has_init || !has_shutdown || !has_count || !has_handle) return false;

    resolve(module_, "nvmlDeviceGetUtilizationRates", api_.utilization_rates);
    resolve(module_, "nvmlDeviceGetTemperature", api_.temperature);
    resolve(module_, "nvmlDeviceGetFanSpeed", api_.fan_speed);
    resolve(module_, "nvmlDeviceGetFanSpeed_v2", api_.fan_speed_v2);
    // RPM 接口是后加的（NVIDIA 驱动 565+ / 较新 NVML）：老驱动解析不到就成了百分比兜底路径。
    resolve(module_, "nvmlDeviceGetFanSpeedRPM", api_.fan_speed_rpm);
    resolve(module_, "nvmlDeviceGetNumFans", api_.num_fans);
    resolve(module_, "nvmlDeviceGetProcessUtilization", api_.process_utilization);
    return true;
  }

  // 首次调用时枚举设备并建立进程采样的时间戳基线。
  const std::vector<NvmlDevice>& ensure_devices() {
    if (devices_enumerated_) return devices_;
    devices_enumerated_ = true;
    if (!initialize()) return devices_;

    unsigned int count = 0;
    if (api_.device_count(&count) != kNvmlSuccess) return devices_;
    for (unsigned int index = 0; index < count; ++index) {
      NvmlDevice device = nullptr;
      if (api_.handle_by_index(index, &device) == kNvmlSuccess && device != nullptr) {
        devices_.push_back(device);
      }
    }
    last_process_timestamp_.assign(devices_.size(), 0);
    return devices_;
  }

  unsigned int fan_count_of(NvmlDevice device) const {
    unsigned int count = 0;
    if (api_.num_fans && api_.num_fans(device, &count) == kNvmlSuccess && count > 0) {
      return count > kMaxFans ? kMaxFans : count;
    }
    return 1;  // 问不到扇数就先试 0 号扇；被动散热卡会在取转速时直接失败。
  }

  bool read_fans(NvmlDevice device, Reading& out) {
    bool any = false;
    const unsigned int fan_count = fan_count_of(device);
    for (unsigned int fan = 0; fan < fan_count; ++fan) {
      // 优先 RPM：守卫里的「风扇超过 3000」是绝对转速口径，百分比顶替不了
      // （0~100 永远小于 3000，用百分比顶替会让这条判据永远不触发）。
      unsigned int rpm = 0;
      if (api_.fan_speed_rpm && api_.fan_speed_rpm(device, fan, &rpm) == kNvmlSuccess) {
        const int value = static_cast<int>(rpm);
        if (!out.fan_rpm_valid || value > out.fan_rpm) {
          out.fan_rpm = value;
          out.fan_rpm_valid = true;
        }
        any = true;
        continue;
      }
      unsigned int percent = 0;
      if (api_.fan_speed_v2 && api_.fan_speed_v2(device, fan, &percent) == kNvmlSuccess) {
        const int value = static_cast<int>(percent);
        if (!out.fan_percent_valid || value > out.fan_percent) {
          out.fan_percent = value;
          out.fan_percent_valid = true;
        }
        any = true;
        continue;
      }
      if (fan == 0 && api_.fan_speed && api_.fan_speed(device, &percent) == kNvmlSuccess) {
        const int value = static_cast<int>(percent);
        if (!out.fan_percent_valid || value > out.fan_percent) {
          out.fan_percent = value;
          out.fan_percent_valid = true;
        }
        any = true;
      }
    }
    return any;
  }

  struct Api {
    InitFn init = nullptr;
    ShutdownFn shutdown = nullptr;
    DeviceCountFn device_count = nullptr;
    HandleByIndexFn handle_by_index = nullptr;
    UtilizationFn utilization_rates = nullptr;
    TemperatureFn temperature = nullptr;
    FanSpeedFn fan_speed = nullptr;
    FanSpeedV2Fn fan_speed_v2 = nullptr;
    FanSpeedRpmFn fan_speed_rpm = nullptr;
    NumFansFn num_fans = nullptr;
    ProcessUtilizationFn process_utilization = nullptr;
  };

  HMODULE module_ = nullptr;
  Api api_{};
  bool initialized_ = false;
  bool devices_enumerated_ = false;
  std::vector<NvmlDevice> devices_;
  std::vector<unsigned long long> last_process_timestamp_;
};

}  // namespace

std::unique_ptr<Backend> detect(std::string* reason) {
  const auto fail = [reason](const char* text) -> std::unique_ptr<Backend> {
    if (reason) *reason = text;
    return nullptr;
  };

  // 只从 System32 搜索：exe 可能被用户放在任意可写目录（README 记过「文件夹带 Low 完整性
  // 标签导致托盘注册失败」这类环境坑），裸 LoadLibraryW(L"nvml.dll") 会被同目录同名 DLL 劫持。
  HMODULE module = LoadLibraryExW(L"nvml.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  if (!module) return fail("未检测到 NVIDIA 驱动（System32 下没有 nvml.dll）");

  std::unique_ptr<NvmlBackend> backend = NvmlBackend::create(module);  // 接管 module 所有权
  if (!backend) return fail("NVIDIA 驱动的 NVML 版本过旧（缺少必需的导出函数）");
  if (!backend->initialize()) return fail("NVIDIA 驱动未响应（NVML 初始化失败）");
  return backend;
}

}  // namespace gpu
}  // namespace metrics
