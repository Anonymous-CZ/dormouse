// 显示控制实现。详见 display.h。
#include "display.h"

// 构建脚本已带 /DWIN32_LEAN_AND_MEAN /DNOMINMAX，这里用预处理判断避免 C4005 重定义告警。
#if !defined(WIN32_LEAN_AND_MEAN)
#define WIN32_LEAN_AND_MEAN
#endif
#if !defined(NOMINMAX)
#define NOMINMAX
#endif
#include <windows.h>
// HDR 状态查询要用 QueryDisplayConfig / DisplayConfigGetDeviceInfo / DISPLAYCONFIG_*。
// 它们在 wingdi.h（windows.h 已含），但 advanced color 那一段被 NTDDI 门控 —— 见上面
// CMakeLists 里NTDDI_VERSION 的说明。

// WIN32_LEAN_AND_MEAN 下 windows.h 不拉 ole2.h，而 WMI 的 BSTR/VARIANT 需要 oleauto.h。
#include <oleauto.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

// DDC/CI（dxva2.lib）：
//  - 低层 API（GetVCPFeatureAndVCPFeatureReply / SetVCPFeature，VCP 0x10）是主路径；
//  - 高层 API（Get/SetMonitorBrightness）只在同一块屏的低层路径失败时兜底。
// 3.7.6 及更早只用了高层 API，见下面 ddc_read/ddc_write 的注释说明为什么那样会失效。
#include <highlevelmonitorconfigurationapi.h>
#include <lowlevelmonitorconfigurationapi.h>
#include <physicalmonitorenumerationapi.h>
#pragma comment(lib, "dxva2.lib")

// WMI（wbemuuid.lib + oleaut32.lib；ole32 已在全局链接）。
#include <wbemidl.h>
#pragma comment(lib, "wbemuuid.lib")
#pragma comment(lib, "oleaut32.lib")

#include "display_math.h"
#include "edid_math.h"
#include "monitor_info_math.h"

namespace display {

namespace {

// ───────────────────────── COM 初始化 RAII（与 volume.cpp 同款） ─────────────────────────
class ScopedCom {
 public:
  ScopedCom() : hr_(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)) {}
  ~ScopedCom() {
    if (hr_ == S_OK) CoUninitialize();
  }
  ScopedCom(const ScopedCom&) = delete;
  ScopedCom& operator=(const ScopedCom&) = delete;
  bool usable() const { return SUCCEEDED(hr_) || hr_ == RPC_E_CHANGED_MODE; }

 private:
  HRESULT hr_;
};

template <typename T>
class ComPtr {
 public:
  ComPtr() = default;
  ~ComPtr() { reset(); }
  ComPtr(const ComPtr&) = delete;
  ComPtr& operator=(const ComPtr&) = delete;
  T** operator&() {
    reset();
    return &ptr_;
  }
  T* operator->() const { return ptr_; }
  T* get() const { return ptr_; }
  void reset() {
    if (ptr_) {
      ptr_->Release();
      ptr_ = nullptr;
    }
  }

 private:
  T* ptr_ = nullptr;
};

// ───────────────────────── 显示器枚举（DDC/CI 路径） ─────────────────────────

struct MonitorEnumCtx {
  std::vector<HMONITOR> handles;
};

BOOL CALLBACK enum_monitors_cb(HMONITOR h, HDC, LPRECT, LPARAM lp) {
  auto* ctx = reinterpret_cast<MonitorEnumCtx*>(lp);
  ctx->handles.push_back(h);
  return TRUE;
}

std::vector<HMONITOR> enum_monitors() {
  MonitorEnumCtx ctx;
  // 仅枚举可见的工作区显示器；镜像/伪显示器会被跳过。
  EnumDisplayMonitors(nullptr, nullptr, enum_monitors_cb,
                      reinterpret_cast<LPARAM>(&ctx));
  return ctx.handles;
}

// 一次把某块屏的三样系统标识取齐：设备名尾段、显示器设备接口 ID、DeviceKey。
//
// 刻意不做「任一失败即整体失败」：远程桌面会话、虚拟显示器、部分显卡驱动上这三样里
// 总有一两项取不到，而调用方要的正是「哪几项有、哪几项没有」，逐项留空即可。
struct MonitorDeviceIds {
  std::string device_name;  // 设备名尾段，如 "DISPLAY1"
  std::wstring device_id;   // 形如 \DISPLAY#DEL40xx#4&2f7e8a4&0&UID4352#{e6f07b5f-...}
  std::wstring device_key;  // 形如 {e6f07b5f-...}\0000
  // 注册表子键路径（相对 Enum 节点）：形如 DISPLAY\DEL40xx\4&2f7e8a4&0&UID4352。
  // 即注册表 EDID 的查找路径 HKLM\SYSTEM\CurrentControlSet\Enum\<本字段>\Device Parameters\EDID。
  std::wstring registry_subkey;
};

MonitorDeviceIds monitor_device_ids(HMONITOR hmon) {
  MonitorDeviceIds ids;
  MONITORINFOEXW info{};
  info.cbSize = sizeof(info);
  if (GetMonitorInfoW(hmon, &info)) {
    // 取设备名后半段（"\\\\.\\DISPLAY1" → "DISPLAY1"）作可读标识。
    // 设备名固定 ASCII，逐字符显式窄化避免 C4244。
    const std::wstring dev = info.szDevice;
    const size_t sep = dev.find_last_of(L'\\');
    const std::wstring tail = sep == std::wstring::npos ? dev : dev.substr(sep + 1);
    ids.device_name.reserve(tail.size());
    for (const wchar_t ch : tail) ids.device_name.push_back(static_cast<char>(ch));

    // 带 EDD_GET_DEVICE_INTERFACE_NAME 才能拿到真正含 EDID 型号的 DeviceID
    // （形如 \DISPLAY#AUO1234#4&...），不带这个标志拿到的是显示适配器名。
    DISPLAY_DEVICEW device{};
    device.cb = sizeof(device);
    if (EnumDisplayDevicesW(info.szDevice, 0, &device, EDD_GET_DEVICE_INTERFACE_NAME)) {
      ids.device_id = device.DeviceID;
      ids.device_key = device.DeviceKey;
    }

    // 注册表路径要用**不带接口名标志**的那份 DeviceID：它是 \?\DISPLAY\DEL40xx\4&...
    // 正好等于 Enum\<DISPLAY\厂商\实例> 这一段。刻意多调一次 EnumDisplayDevicesW，
    // 而不是从接口名形态做字符串替换 —— 替换要同时处理 # 与 \ 的互转和结尾 #{...} 的
    // 截断，漏一处就会读到**另一块屏**的 EDID，而界面上完全看不出来（型号串得很像）。
    DISPLAY_DEVICEW reg_device{};
    reg_device.cb = sizeof(reg_device);
    if (EnumDisplayDevicesW(info.szDevice, 0, &reg_device, 0)) {
      const std::wstring& raw = reg_device.DeviceID;
      // 去掉前导 "\?\"（注册表里没有这一段）。
      size_t start = 0;
      if (raw.size() > 3 && raw.compare(0, 3, L"\\?\\") == 0) start = 3;
      if (start < raw.size()) ids.registry_subkey = raw.substr(start);
    }
  }
  return ids;
}

// 从注册表读这块屏的 EDID 原始块（EDID 第二来源，Twinkle Tray 同款做法）。
//
// 路径：HKLM\SYSTEM\CurrentControlSet\Enum\<设备>\<实例>\Device Parameters 的 EDID 值。
// Windows 把它存成 REG_DWORD（长度信息就编码在类型里），所以按 DWORD 读；
// 部分驱动写成 REG_BINARY，两种都试一遍。
//
// 读不到就返回 false —— 这是正常的降级路径（虚拟显示器、远程桌面会话、
// 权限不足、或 EDID 被显示器 OSD 关掉），不该当成错误。
bool read_registry_edid(const std::wstring& registry_subkey, unsigned char* out,
                        std::size_t capacity) {
  if (registry_subkey.empty() || out == nullptr || capacity < edid_math::kBaseBlockSize) {
    return false;
  }

  // 逐级打开而不是拼一个长路径字符串：拼接要用 wcscat_s 一路拼到底，
  // 任何一段含非法字符都会失败在中途，还得回查到底哪一段不对。
  HKEY enum_key = nullptr;
  std::wstring base_path = L"SYSTEM\\CurrentControlSet\\Enum\\";
  base_path += registry_subkey;
  if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, base_path.c_str(), 0, KEY_READ, &enum_key) != ERROR_SUCCESS) {
    return false;
  }
  HKEY params_key = nullptr;
  const bool opened_params =
      RegOpenKeyExW(enum_key, L"Device Parameters", 0, KEY_READ, &params_key) == ERROR_SUCCESS;
  RegCloseKey(enum_key);
  if (!opened_params) return false;

  DWORD value_type = 0;
  DWORD value_size = static_cast<DWORD>(capacity);
  const LSTATUS read_rc =
      RegQueryValueExW(params_key, L"EDID", nullptr, &value_type, out, &value_size);
  RegCloseKey(params_key);

  if (read_rc != ERROR_SUCCESS) return false;
  // REG_DWORD 的长度字段本身就等于数据长度（字节），REG_BINARY 同理；
  // 其它类型（REG_MULTI_SZ 等）不是 EDID，直接判无效。
  const bool size_ok =
      (value_type == REG_DWORD || value_type == REG_BINARY) &&
      value_size >= edid_math::kBaseBlockSize;
  return size_ok;
}

// 宽串 → UTF-8。std::string 在本文件里一律按 UTF-8 使用（界面按 UTF-8 绘制），
// 而 GetMonitorInfo / EnumDisplayDevices / WMI 给的都是宽字符，逐字符窄化只能保住 ASCII。
std::string to_utf8(const std::wstring& text) {
  if (text.empty()) return std::string();
  const int need = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                       nullptr, 0, nullptr, nullptr);
  if (need <= 0) return std::string();
  std::string out(static_cast<size_t>(need), '\0');
  WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), &out[0], need,
                      nullptr, nullptr);
  return out;
}

std::string monitor_name(HMONITOR hmon) {
  const std::string name = monitor_device_ids(hmon).device_name;
  return name.empty() ? std::string("monitor") : name;
}

// ───────────────────────── DDC/CI 通道（RAII 打开物理显示器） ─────────────────────────

// MCCS VCP 码：0x10 = Luminance（亮度）。这是 DDC/CI 里调整背光的标准码位，
// Twinkle Tray / Monitorian / ClickMonitorDDC 走的都是它。
constexpr BYTE kVcpLuminance = 0x10;

// 一次尝试失败后的喘息时间：DDC/CI 刚被唤醒 / 总线刚被别的进程占用时，
// 立刻重发常常直接成功。
constexpr DWORD kDdcRetryDelayMs = 45;

// 「快失败」阈值。DDC/CI 被显示器 OSD 关掉时的失败是一次干净的 NAK（几十毫秒），
// 值得重试；而 I2C 超时要等到近 1 秒 —— 那种失败重试救不回来，只会把页面的
// 「读取中…」和心跳线程拖长一倍，因此按耗时决定是否再试。
constexpr ULONGLONG kDdcQuickFailureMs = 350;

// 一个 HMONITOR 下的物理显示器句柄组。按 GetNumberOfPhysicalMonitorsFromHMONITOR 报出的
// 数量整组打开（MSDN 示例的做法）：3.7.6 固定只申请 1 个句柄，当一块屏下挂了多个物理显示器
// （DisplayPort MST 菊花链、部分 KVM / 虚拟显示驱动）时，既可能直接失败，也可能只是拿到
// 不挂 DDC 总线的那一块 —— 两种情况都会让该屏看起来「不支持亮度调节」。
class PhysicalMonitors {
 public:
  explicit PhysicalMonitors(HMONITOR hmon) {
    DWORD count = 0;
    if (!GetNumberOfPhysicalMonitorsFromHMONITOR(hmon, &count) || count == 0) return;
    items_.resize(count);
    if (!GetPhysicalMonitorsFromHMONITOR(hmon, count, items_.data())) items_.clear();
  }
  ~PhysicalMonitors() { release(); }
  PhysicalMonitors(const PhysicalMonitors&) = delete;
  PhysicalMonitors& operator=(const PhysicalMonitors&) = delete;

  bool empty() const { return items_.empty(); }
  size_t size() const { return items_.size(); }
  HANDLE handle(size_t index) const { return items_[index].hPhysicalMonitor; }
  // 描述符即 EDID 里的「显示器内部名称」（多数屏就是型号/产品名），由
  // GetPhysicalMonitorsFromHMONITOR 一并带回来了，取它不需要任何额外系统调用。
  //
  // **按值返回**：底层成员是 WCHAR[CCHDEVICENAME] 字符数组，返回 const std::wstring&
  // 会返回一个指向临时对象的引用（悬垂）。调用方经 to_utf8 转窄，拷贝一次可忽略。
  std::wstring description(size_t index) const {
    return items_[index].szPhysicalMonitorDescription;
  }

 private:
  void release() {
    if (!items_.empty()) {
      DestroyPhysicalMonitors(static_cast<DWORD>(items_.size()), items_.data());
      items_.clear();
    }
  }
  std::vector<PHYSICAL_MONITOR> items_;
};

// 低层 VCP 读。这是 DDC/CI 通道的核心路径（外接屏、以及没有 WMI 实例的屏）：
//
// dxva2 的高层 API（GetMonitorBrightness / SetMonitorBrightness）会先要求显示器通过
// VCP 0xDF 返回完整的 MCCS capability 串，再从里面找 MC_CAPS_BRIGHTNESS 位；很多显示器
// （HDMI/转接输出、固件较老、DDC/CI 刚被唤醒）压根不回这串能力信息，于是高层 API 一律
// 返回「不支持」—— 屏幕实际完全能被 SetVCPFeature 控制。Twinkle Tray 这类工具能正常
// 调亮度，正是因为它们直接读写 VCP 0x10，不做能力位判断。
bool vcp_read(HANDLE monitor, DWORD& out_level, DWORD& out_max) {
  for (int attempt = 0; attempt < 2; ++attempt) {
    const ULONGLONG begin = GetTickCount64();
    MC_VCP_CODE_TYPE type = MC_MOMENTARY;
    DWORD current = 0;
    DWORD peak = 0;
    if (GetVCPFeatureAndVCPFeatureReply(monitor, kVcpLuminance, &type, &current, &peak) &&
        peak > 0) {
      out_level = current;
      out_max = peak;
      return true;
    }
    if (GetTickCount64() - begin > kDdcQuickFailureMs) break;  // 慢失败：重试没有意义
    Sleep(kDdcRetryDelayMs);
  }
  return false;
}

// 低层 VCP 写。
bool vcp_write(HANDLE monitor, DWORD raw_level) {
  for (int attempt = 0; attempt < 2; ++attempt) {
    const ULONGLONG begin = GetTickCount64();
    if (SetVCPFeature(monitor, kVcpLuminance, raw_level)) return true;
    if (GetTickCount64() - begin > kDdcQuickFailureMs) break;
    Sleep(kDdcRetryDelayMs);
  }
  return false;
}

// 高层 API 读（兜底）。
bool high_level_read(HANDLE monitor, DWORD& out_level, DWORD& out_max) {
  DWORD min_level = 0;
  DWORD current = 0;
  DWORD max_level = 0;
  if (!GetMonitorBrightness(monitor, &min_level, &current, &max_level) || max_level == 0) {
    return false;
  }
  out_level = current;
  out_max = max_level;
  return true;
}

// 高层 API 写（兜底）。读不到 min/max 也要试一把：部分显示器只写不读。
bool high_level_write(HANDLE monitor, DWORD raw_level) {
  DWORD min_level = 0;
  DWORD current = 0;
  DWORD max_level = 0;
  if (GetMonitorBrightness(monitor, &min_level, &current, &max_level) && max_level > min_level) {
    return SetMonitorBrightness(monitor, std::clamp(raw_level, min_level, max_level)) != FALSE;
  }
  return SetMonitorBrightness(monitor, std::clamp<DWORD>(raw_level, 0, 100)) != FALSE;
}

struct DdcReading {
  bool ok = false;   // 读到了当前亮度
  size_t hit = 0;    // 命中的物理显示器下标（在 PhysicalMonitors 内）
  DWORD level = 0;
  DWORD max = 100;
};

// 在通道内找一块「读得到亮度」的物理显示器。必须逐块试：MST / KVM 场景下通常只有
// 其中一块真正挂在 DDC 总线上，其余句柄存在但一问三不知。
DdcReading ddc_read(const PhysicalMonitors& monitors) {
  DdcReading reading;
  for (size_t i = 0; i < monitors.size(); ++i) {
    DWORD level = 0;
    DWORD max = 0;
    if (vcp_read(monitors.handle(i), level, max) ||
        high_level_read(monitors.handle(i), level, max)) {
      reading.ok = true;
      reading.hit = i;
      reading.level = level;
      reading.max = max;
      return reading;
    }
  }
  return reading;
}

// 写亮度。两条与 3.7.6 不同的关键行为：
//  1. 不要求先读成功。前一版是「读得到才写」，于是只写不读的固件（读请求不回、写请求照做）
//     会被整体判成「不支持」，而 Twinkle Tray 这类工具能调正是因为它们不检查读回结果。
//  2. 读到值的那块物理显示器就是该写的通道，优先只写它；读不出来时逐块试。
bool ddc_write(const PhysicalMonitors& monitors, const DdcReading& reading, DWORD raw_level) {
  if (reading.ok && reading.hit < monitors.size()) {
    const HANDLE monitor = monitors.handle(reading.hit);
    return vcp_write(monitor, raw_level) || high_level_write(monitor, raw_level);
  }
  for (size_t i = 0; i < monitors.size(); ++i) {
    const HANDLE monitor = monitors.handle(i);
    if (vcp_write(monitor, raw_level) || high_level_write(monitor, raw_level)) return true;
  }
  return false;
}

// ───────────────────────── WMI 亮度（内屏回退路径） ─────────────────────────

// 一次 WMI 会话：COM 公寓初始化与 root\wmi 连接绑在一起存活。
//
// 3.7.6 的 wmi_connect() 是在函数内部局部 CoInitialize、返回前就 CoUninitialize，
// 调用方随后继续使用 IWbemServices —— 相当于在已关闭的 COM 公寓上调用代理对象，
// 属于「有时能用、有时莫名失败」的经典坑。成员声明顺序保证析构时先释放代理、
// 再反初始化 COM。
class WmiSession {
 public:
  WmiSession() {
    if (!com_.usable()) return;
    ComPtr<IWbemLocator> locator;
    HRESULT hr = CoCreateInstance(CLSID_WbemLocator, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_IWbemLocator, reinterpret_cast<void**>(&locator));
    if (FAILED(hr) || !locator.get()) return;

    BSTR path = SysAllocString(L"root\\wmi");
    hr = locator->ConnectServer(path, nullptr, nullptr, nullptr, 0, nullptr, nullptr, &svc_);
    SysFreeString(path);
    if (FAILED(hr) || !svc_.get()) {
      svc_.reset();
      return;
    }
    hr = CoSetProxyBlanket(svc_.get(), RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, nullptr,
                           RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE, nullptr,
                           EOAC_NONE);
    if (FAILED(hr)) svc_.reset();
  }

  bool usable() const { return svc_.get() != nullptr; }
  IWbemServices* services() const { return svc_.get(); }

 private:
  ScopedCom com_;
  ComPtr<IWbemServices> svc_;
};

// ───────────────────────── WMI 取值助手 ─────────────────────────
//
// 四类查询（亮度 / EDID / 视频接口 / 物理尺寸）都只是「枚举某个类、逐个实例取几个字段」，
// 于是把枚举循环与取值形态各收成一个函数；每处 VARIANT 都在自己的作用域里 VariantClear，
// BSTR / SAFEARRAY 由系统分配与释放，本文件不接管它们的所有权。

// 枚举 root\wmi 下的一个类，对每个实例调用一次 fn(obj)。类不存在 / 枚举失败时安静返回
// —— 这些查询全部是「有则更好」的补充信息，缺任何一类都不该影响其余字段。
//
// timeout_ms 传 WBEM_INFINITE 表示无限等（亮度真值那条路径沿用既有行为）；屏幕信息
// 那几条查询传有限超时：WMI 走的是 COM 代理，机器上 WMI 服务异常时可能长时间不返回，
// 而 display_host 的工作线程是亮度操作的同一个线程，不能被它拖住。
template <typename Fn>
void wmi_for_each_instance(IWbemServices* svc, const wchar_t* class_name, long timeout_ms,
                           Fn&& fn) {
  if (svc == nullptr) return;
  ComPtr<IEnumWbemClassObject> enumerator;
  BSTR cls = SysAllocString(class_name);
  const HRESULT hr =
      svc->CreateInstanceEnum(cls, WBEM_FLAG_FORWARD_ONLY, nullptr, &enumerator);
  SysFreeString(cls);
  if (FAILED(hr) || !enumerator.get()) return;

  IWbemClassObject* obj = nullptr;
  ULONG returned = 0;
  while (enumerator->Next(timeout_ms, 1, &obj, &returned) == S_OK && returned) {
    fn(obj);
    obj->Release();  // Next() 交出的是 AddRef 过的裸指针，归还后才能安全进入下一轮
  }
}

// 屏幕信息类查询的超时（毫秒）。root\wmi 的显示器类是本地提供者，毫秒级到百毫秒级
// 就该返回；给 2 秒足够宽松，又不至于让「展开」等上几十秒还没反应。
constexpr long kMonitorInfoWmiTimeoutMs = 2000;

// 取实例名（WMI 里各实例的关联键，root\wmi 下与显示器设备实例名同格式）。
std::wstring wmi_instance_name(IWbemClassObject* obj) {
  VARIANT v;
  VariantInit(&v);
  std::wstring name;
  if (SUCCEEDED(obj->Get(L"InstanceName", 0, &v, nullptr, nullptr)) && v.vt == VT_BSTR &&
      v.bstrVal) {
    name = v.bstrVal;
  }
  VariantClear(&v);
  return name;
}

// 取整数字段。同一语义在不同 WMI 类 / 驱动上会报成不同的 vt，这里一并接受；
// 取不到或类型不认识一律返回 -1，由调用方显示「未知」。
long long wmi_int(IWbemClassObject* obj, const wchar_t* field) {
  VARIANT v;
  VariantInit(&v);
  long long out = -1;
  if (SUCCEEDED(obj->Get(field, 0, &v, nullptr, nullptr))) {
    switch (v.vt) {
      case VT_UI1:
      case VT_UI2:
      case VT_UI4:
      case VT_UINT:
        out = static_cast<long long>(v.ulVal);
        break;
      case VT_I1:
      case VT_I2:
      case VT_I4:
      case VT_INT:
        out = static_cast<long long>(v.lVal);
        break;
      case VT_BOOL:
        out = v.boolVal ? 1 : 0;
        break;
      default:
        break;
    }
  }
  VariantClear(&v);
  return out;
}

// 取 WMI 的字符串数组字段。WmiMonitorID 的四个文本属性（UserFriendlyName /
// ManufacturerName / ProductCodeID / SerialNumberID）在 MOF 里是 string[]，但返回的
// PROPVARIANT 类型**随提供者而变**：不少机器回 VT_UI2 数组（每元素一个 uint16 码位），
// 也有回 VT_BSTR 数组的。只认一种的话，另一种机器上整个字段恒为空 —— 而症状恰好是
// 「型号显示成 Generic PnP Monitor」：WMI 这几项全空 → 逐字段回退到 DDC 描述符，
// 而 DDC 描述符在没装认脸 INF 的屏上正是那个占位名。
std::wstring wmi_string_array(IWbemClassObject* obj, const wchar_t* field) {
  VARIANT v;
  VariantInit(&v);
  std::wstring out;
  if (SUCCEEDED(obj->Get(field, 0, &v, nullptr, nullptr)) &&
      (v.vt == (VT_UI2 | VT_ARRAY) || v.vt == (VT_I2 | VT_ARRAY) ||
       v.vt == (VT_UI4 | VT_ARRAY) || v.vt == (VT_I4 | VT_ARRAY) ||
       v.vt == (VT_BSTR | VT_ARRAY))) {
    LPSAFEARRAY sa = v.parray;
    const bool is_bstr = (v.vt == (VT_BSTR | VT_ARRAY));
    LONG lo = 0;
    LONG hi = 0;
    if (SUCCEEDED(SafeArrayGetLBound(sa, 1, &lo)) &&
        SUCCEEDED(SafeArrayGetUBound(sa, 1, &hi))) {
      for (LONG i = lo; i <= hi; ++i) {
        if (is_bstr) {
          BSTR item = nullptr;
          if (!SUCCEEDED(SafeArrayGetElement(sa, &i, &item)) || item == nullptr) break;
          out.append(item);
          SysFreeString(item);  // SafeArrayGetElement 取出的 BSTR 由调用方释放
        } else {
          WORD ch = 0;
          if (!SUCCEEDED(SafeArrayGetElement(sa, &i, &ch))) break;
          if (ch == 0) break;  // 定长数组用 0 补齐
          out.push_back(static_cast<wchar_t>(ch));
        }
      }
    }
  }
  VariantClear(&v);
  while (!out.empty() && (out.back() == ' ' || out.back() == '\t')) out.pop_back();
  return out;
}

// 读取所有 WMI 亮度实例：{instanceName, current, levels[]}。
struct WmiBrightness {
  std::wstring instance_name;
  int current = -1;
  std::vector<int> levels;
};

std::vector<WmiBrightness> wmi_list_brightness() {
  std::vector<WmiBrightness> out;
  WmiSession session;
  if (!session.usable()) return out;

  wmi_for_each_instance(session.services(), L"WmiMonitorBrightness", WBEM_INFINITE,
                       [&out](IWbemClassObject* obj) {
    WmiBrightness entry;
    entry.instance_name = wmi_instance_name(obj);
    // CurrentBrightness（uint8）
    const long long current = wmi_int(obj, L"CurrentBrightness");
    if (current >= 0) entry.current = static_cast<int>(current);
    // Levels（uint8 数组）
    VARIANT v;
    VariantInit(&v);
    if (SUCCEEDED(obj->Get(L"Levels", 0, &v, nullptr, nullptr)) && v.vt == (VT_UI1 | VT_ARRAY)) {
      LPSAFEARRAY sa = v.parray;
      LONG lo = 0, hi = 0;
      if (SUCCEEDED(SafeArrayGetLBound(sa, 1, &lo)) &&
          SUCCEEDED(SafeArrayGetUBound(sa, 1, &hi))) {
        for (LONG i = lo; i <= hi; ++i) {
          BYTE val = 0;
          if (SUCCEEDED(SafeArrayGetElement(sa, &i, &val))) entry.levels.push_back(static_cast<int>(val));
        }
      }
    }
    VariantClear(&v);

    if (!entry.instance_name.empty()) out.push_back(std::move(entry));
  });
  return out;
}

// 往方法入参对象里写一个无符号整数。
//
// 为什么要有这个「试两次」的包装：同一台机器上实测，把 WmiSetBrightness 的 Timeout
// （CIM 里声明为 uint32）写成 VT_UI4 会被 Put 以 WBEM_E_TYPE_MISMATCH(0x80041005) 拒绝，
// 而写 VT_I4 却能过 —— WMI 对方法入参的类型校验在不同 Windows 版本/驱动实现上并不一致。
// 类型写不进去的后果是 ExecMethod 报 WBEM_E_INVALID_PARAMETER(0x80041008)，
// 整次调亮度就此静默失败，所以两种整型都试一遍，别让一次合法调用被类型细节挡掉。
bool put_uint(IWbemClassObject* params, const wchar_t* name, unsigned long value) {
  VARIANT v;
  VariantInit(&v);
  v.vt = VT_I4;
  v.lVal = static_cast<LONG>(value);
  HRESULT hr = params->Put(name, 0, &v, 0);
  VariantClear(&v);
  if (SUCCEEDED(hr)) return true;

  VariantInit(&v);
  v.vt = VT_UI4;
  v.ulVal = value;
  hr = params->Put(name, 0, &v, 0);
  VariantClear(&v);
  return SUCCEEDED(hr);
}

// 通过 WMI 的 WmiMonitorBrightnessMethods.WmiSetBrightness 写亮度。
//
// 与 3.7.6 的两处要害差异（前者是「内屏调不动亮度」的直接原因）：
//  1. 方法签名必须从**类对象**上取：`GetObject("WmiMonitorBrightnessMethods")` →
//     `GetMethod("WmiSetBrightness")` → `SpawnInstance()`，再拿实例的 __RELPATH 去
//     ExecMethod。旧实现在**实例**上调 GetMethod，在 Windows 11 + 该显示驱动上直接返回
//     WBEM_E_ILLEGAL_OPERATION(0x8004101E)，于是 ExecMethod 从未被调用过，外层只看到
//     “失败”，整块内屏被判成「不支持亮度调节」（Twinkle Tray 之类工具能调，正因为它
//     们是照 MSDN 的类 → SpawnInstance 路径做的）。
//  2. 检查方法自身的 ReturnValue：只判 ExecMethod 的 HRESULT 会把「驱动拒绝了这次写入」
//     当成成功上报，用户看到的就是「提示成功但屏幕没变」。
bool wmi_set(const WmiBrightness& target, int percent) {
  WmiSession session;
  if (!session.usable()) return false;
  IWbemServices* svc = session.services();

  // WMI 内屏只接受 Levels 里的离散档位，先吸附到最近的一档。
  const int raw = math::snap_to_level(std::clamp(percent, 0, 100), target.levels);

  // ── 1. 从类对象取方法入参模板 ──
  BSTR cls_name = SysAllocString(L"WmiMonitorBrightnessMethods");
  ComPtr<IWbemClassObject> cls;
  HRESULT hr = svc->GetObject(cls_name, 0, nullptr, &cls, nullptr);
  if (FAILED(hr) || !cls.get()) {
    SysFreeString(cls_name);
    return false;
  }
  ComPtr<IWbemClassObject> in_def;
  hr = cls->GetMethod(L"WmiSetBrightness", 0, &in_def, nullptr);
  if (FAILED(hr) || !in_def.get()) {
    SysFreeString(cls_name);
    return false;
  }
  ComPtr<IWbemClassObject> in_params;
  hr = in_def->SpawnInstance(0, &in_params);
  if (FAILED(hr) || !in_params.get()) {
    SysFreeString(cls_name);
    return false;
  }

  VARIANT brightness;
  VariantInit(&brightness);
  brightness.vt = VT_UI1;
  brightness.ulVal = 0;
  brightness.bVal = static_cast<BYTE>(raw);
  const bool params_ok = put_uint(in_params.get(), L"Timeout", 1) &&  // 秒，立即生效
                         SUCCEEDED(in_params->Put(L"Brightness", 0, &brightness, 0));
  VariantClear(&brightness);
  if (!params_ok) {
    SysFreeString(cls_name);
    return false;
  }

  // ── 2. 枚举实例，按 InstanceName 找到目标屏后 ExecMethod ──
  ComPtr<IEnumWbemClassObject> enumerator;
  hr = svc->CreateInstanceEnum(cls_name, WBEM_FLAG_FORWARD_ONLY, nullptr, &enumerator);
  SysFreeString(cls_name);
  if (FAILED(hr) || !enumerator.get()) return false;

  bool done = false;
  IWbemClassObject* obj = nullptr;
  ULONG returned = 0;
  while (!done && enumerator->Next(WBEM_INFINITE, 1, &obj, &returned) == S_OK && returned) {
    VARIANT vname;
    VariantInit(&vname);
    std::wstring name;
    if (SUCCEEDED(obj->Get(L"InstanceName", 0, &vname, nullptr, nullptr)) &&
        vname.vt == VT_BSTR && vname.bstrVal) {
      name = vname.bstrVal;
    }
    VariantClear(&vname);

    if (name == target.instance_name) {
      VARIANT vpath;
      VariantInit(&vpath);
      std::wstring relpath;
      if (SUCCEEDED(obj->Get(L"__RELPATH", 0, &vpath, nullptr, nullptr)) &&
          vpath.vt == VT_BSTR && vpath.bstrVal) {
        relpath = vpath.bstrVal;
      }
      VariantClear(&vpath);

      if (!relpath.empty()) {
        IWbemClassObject* out_params = nullptr;
        BSTR obj_path = SysAllocString(relpath.c_str());
        BSTR method = SysAllocString(L"WmiSetBrightness");
        const HRESULT ex = svc->ExecMethod(obj_path, method, 0, nullptr, in_params.get(),
                                          &out_params, nullptr);
        SysFreeString(method);
        SysFreeString(obj_path);
        if (SUCCEEDED(ex)) {
          // ReturnValue 为 0 才代表驱动真的接受了这次写入；缺字段时（个别驱动不返回
          // out 参数）保守按成功处理，避免把能用的机器判成不支持。
          done = true;
          if (out_params) {
            VARIANT vr;
            VariantInit(&vr);
            if (SUCCEEDED(out_params->Get(L"ReturnValue", 0, &vr, nullptr, nullptr)) &&
                (vr.vt == VT_I4 || vr.vt == VT_UI4)) {
              const long code = vr.vt == VT_UI4 ? static_cast<long>(vr.ulVal) : vr.lVal;
              done = (code == 0);
            }
            VariantClear(&vr);
          }
        }
        if (out_params) out_params->Release();
      }
    }
    obj->Release();
  }
  return done;
}

// ───────────────────────── 显示器 ↔ WMI 实例关联 ─────────────────────────

// 只保留大写字母与数字，用于把两种不同格式的设备标识归一化后比较。
std::string alnum_upper(const std::wstring& text) {
  std::string out;
  out.reserve(text.size());
  for (const wchar_t ch : text) {
    if (ch >= L'0' && ch <= L'9') {
      out.push_back(static_cast<char>(ch));
    } else if (ch >= L'A' && ch <= L'Z') {
      out.push_back(static_cast<char>(ch));
    } else if (ch >= L'a' && ch <= L'z') {
      out.push_back(static_cast<char>(ch - L'a' + 'A'));
    }
  }
  return out;
}

// HMONITOR → 设备实例键。取不到返回空串。
// EnumDisplayDevicesW 带 EDD_GET_DEVICE_INTERFACE_NAME 时，显示器 DeviceID 形如
// "\\?\DISPLAY#AUO1234#4&2f7e8a4&0&UID4352#{e6f07b5f-...}"，与 WMI 的 InstanceName
// "DISPLAY\AUO1234\4&2f7e8a4&0&UID4352_0" 只差分隔符与结尾序号，归一化后可直接相等。
std::string monitor_instance_key(HMONITOR hmon) {
  std::wstring id = monitor_device_ids(hmon).device_id;
  if (id.empty()) return std::string();
  const size_t guid_sep = id.find(L"#{");
  if (guid_sep != std::wstring::npos) id.resize(guid_sep);
  return alnum_upper(id);
}

// WMI 实例名 → 归一化键（去掉结尾的 "_<序号>"）。
std::string wmi_instance_key(const std::wstring& instance_name) {
  std::wstring name = instance_name;
  const size_t underscore = name.find_last_of(L'_');
  if (underscore != std::wstring::npos && underscore + 1 < name.size()) {
    bool digits = true;
    for (size_t i = underscore + 1; i < name.size(); ++i) {
      if (name[i] < L'0' || name[i] > L'9') {
        digits = false;
        break;
      }
    }
    if (digits) name.resize(underscore);
  }
  return alnum_upper(name);
}

// 建立「显示器下标 → WMI 实例下标」映射（-1 表示该屏没有可用的 WMI 实例）。
//
// 3.7.6 是无条件按下标对齐（wmi[i] 给 monitors[i]）。笔记本内屏 + 外接屏时 WMI 往往
// 只有内屏一条记录，于是「调外接屏」会把内屏亮度写掉。改为优先按设备实例名精确关联；
// 只有在一条都对不上、且两边数量相同（下标对齐至少是自洽的）时才退回老行为。
//
// key_of 让同一套关联逻辑服务多个 WMI 类（亮度 / EDID / 视频接口 / 物理尺寸）：
// 它们按实例名关联的方式完全一样，复制四份必然漂移。
template <typename Entry, typename KeyOf>
std::vector<int> map_instances_to_monitors(const std::vector<HMONITOR>& monitors,
                                           const std::vector<Entry>& entries, KeyOf key_of) {
  std::vector<int> map(monitors.size(), -1);
  if (entries.empty()) return map;

  bool any_matched = false;
  for (size_t i = 0; i < monitors.size(); ++i) {
    const std::string key = monitor_instance_key(monitors[i]);
    if (key.empty()) continue;
    for (size_t e = 0; e < entries.size(); ++e) {
      if (key_of(entries[e]) == key) {
        map[i] = static_cast<int>(e);
        any_matched = true;
        break;
      }
    }
  }
  if (!any_matched && entries.size() == monitors.size()) {
    for (size_t i = 0; i < map.size(); ++i) map[i] = static_cast<int>(i);
  }
  return map;
}

// 各类 WMI 实例的统一取键方式（供上面的模板使用）。
std::string wmi_key_of(const std::wstring& instance_name) {
  return wmi_instance_key(instance_name);
}

// 从映射表里取实例下标；越界与 -1（该屏没有对应实例）都归一成「无效下标」，
// 调用方只需一次 `idx < vec.size()` 判断。
size_t index_of(const std::vector<int>& map, size_t monitor) {
  if (monitor >= map.size() || map[monitor] < 0) return static_cast<size_t>(-1);
  return static_cast<size_t>(map[monitor]);
}

std::vector<int> map_wmi_to_monitors(const std::vector<HMONITOR>& monitors,
                                     const std::vector<WmiBrightness>& wmi) {
  return map_instances_to_monitors(
      monitors, wmi, [](const WmiBrightness& e) { return wmi_key_of(e.instance_name); });
}

// ───────────────────────── 屏幕身份信息（3.18.0 屏幕信息展开块） ─────────────────────────
//
// 三个类都是 root\wmi 下的显示器描述类，与 WmiMonitorBrightness 共用同一个命名空间，
// 由同一个 WmiSession 一次性查完（每次 WmiSession 都要 ConnectServer，分三次等于
// 把开销翻三倍）。任何一类查不到都只影响它自己那几个字段。
//
// 3.18.1：这一层现在只是**第一级来源**。它给出的是友好名、厂商、产品代码、序列号与
// 物理尺寸；型号为空时由注册表 EDID 与 DDC 描述符按字段补齐（见 monitor_info_math.h）。

// WmiMonitorID：友好名 / 厂商 / 产品代码 / 序列号。
//
// 刻意**不再**在这里把友好名拼成「厂商 + 产品代码」：那是兜底该做的事，而兜底要在
// 所有来源都试过之后再做（否则 WMI 缺型号时会盖掉 EDID 里更好的型号名）。
struct WmiMonitorId {
  std::wstring instance_name;
  monitor_info_math::Identity identity;  // model_name 放 UserFriendlyName，其余按字面
};

std::vector<WmiMonitorId> wmi_list_monitor_ids(IWbemServices* svc) {
  std::vector<WmiMonitorId> out;
  wmi_for_each_instance(svc, L"WmiMonitorID", kMonitorInfoWmiTimeoutMs, [&out](IWbemClassObject* obj) {
    WmiMonitorId entry;
    entry.instance_name = wmi_instance_name(obj);
    entry.identity.model_name = to_utf8(wmi_string_array(obj, L"UserFriendlyName"));
    entry.identity.manufacturer = to_utf8(wmi_string_array(obj, L"ManufacturerName"));
    entry.identity.product_code = to_utf8(wmi_string_array(obj, L"ProductCodeID"));
    entry.identity.serial = to_utf8(wmi_string_array(obj, L"SerialNumberID"));
    if (!entry.instance_name.empty()) out.push_back(std::move(entry));
  });
  return out;
}

// VideoOutputTechnology → 人话。取值与 d3dkmthk.h 的 D3DKMDT_VIDEO_OUTPUT_TECHNOLOGY 一致；
// 刻意不引入 d3d 头（MinGW 侧未必齐全），只把用得到的几个列出来。
// 未列出的已知取值统一给「其他」——「知道是别的接口但叫不出名字」比「未知」对用户更有用；
// 只有字段读不到时才留空（= 未知）。
const char* connection_name(long long vot) {
  switch (vot) {
    case 1:   return "VGA";          // D3DKMDT_VOT_HD15
    case 5:   return "DVI";          // D3DKMDT_VOT_HD422（双链路 DVI）
    case 14:  // D3DKMDT_VOT_DISPLAYPORT_EMBEDDED
    case 15:  // D3DKMDT_VOT_DISPLAYPORT_EXTERNAL
    case 30:  // D3DKMDT_VOT_DISPLAYPORT_USB_TUNNEL
      return "DisplayPort";
    case 16:  // D3DKMDT_VOT_HDMI_AUDIO
    case 17:  // D3DKMDT_VOT_HDMI
      return "HDMI";
    case 20:  return "DVI";          // D3DKMDT_VOT_DVI
    case 21:  return "LVDS";         // D3DKMDT_VOT_LVDS（笔记本内屏面板）
    case 22:  return "复合视频";       // D3DKMDT_VOT_COMPOSITE
    case 23:  return "S-Video";      // D3DKMDT_VOT_SVIDEO
    case 26:  return "Miracast";     // D3DKMDT_VOT_MIRACAST
    default:  return "其他";
  }
}

struct WmiConnection {
  std::wstring instance_name;
  std::string connection;
};

std::vector<WmiConnection> wmi_list_connection_params(IWbemServices* svc) {
  std::vector<WmiConnection> out;
  wmi_for_each_instance(svc, L"WmiMonitorConnectionParams", kMonitorInfoWmiTimeoutMs,
                        [&out](IWbemClassObject* obj) {
    WmiConnection entry;
    entry.instance_name = wmi_instance_name(obj);
    const long long vot = wmi_int(obj, L"VideoOutputTechnology");
    if (vot >= 0) entry.connection = connection_name(vot);
    if (!entry.instance_name.empty()) out.push_back(std::move(entry));
  });
  return out;
}

// 面板物理尺寸（厘米）。
struct WmiBasicParams {
  std::wstring instance_name;
  int width_cm = 0;
  int height_cm = 0;
};

std::vector<WmiBasicParams> wmi_list_basic_display_params(IWbemServices* svc) {
  std::vector<WmiBasicParams> out;
  wmi_for_each_instance(svc, L"WmiMonitorBasicDisplayParams", kMonitorInfoWmiTimeoutMs,
                        [&out](IWbemClassObject* obj) {
    WmiBasicParams entry;
    entry.instance_name = wmi_instance_name(obj);
    const long long w = wmi_int(obj, L"MaxHorizontalImageSize");
    const long long h = wmi_int(obj, L"MaxVerticalImageSize");
    // 单位是厘米；EDID 允许写 0 表示未知，这里只接受合理范围，避免坏值把布局撑变形。
    if (w > 0 && w < 1000) entry.width_cm = static_cast<int>(w);
    if (h > 0 && h < 1000) entry.height_cm = static_cast<int>(h);
    if (!entry.instance_name.empty()) out.push_back(std::move(entry));
  });
  return out;
}

// DISPLAYCONFIG_DEVICE_INFO_TYPE 里本文件用到的两个取值。
//
// Windows SDK 在 10.0.26100 前后改过一次名（DISPLAYCONFIG_GET_SOURCE_DEVICE_NAME →
// DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME，另有一批同时期改名），而枚举成员不是宏，
// 没法用 #if defined 做版本兼容。这里直接写 ABI 固定不变的数值，代价是「对不上名字就
// 编译报错」，换来的是新旧 SDK 与 MinGW 都能编。
constexpr DISPLAYCONFIG_DEVICE_INFO_TYPE kDeviceInfoGetSourceName =
    static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(1);
constexpr DISPLAYCONFIG_DEVICE_INFO_TYPE kDeviceInfoGetAdvancedColor =
    static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(9);

// 每块屏的 HDR 状态。与其他字段不同，它没有「第二个来源」，因此查不到就是查不到。
struct HdrState {
  std::string device_name;  // 系统设备名（"\\.\DISPLAY1"），与 MONITORINFOEX::szDevice 同格式
  std::string hdr;          // "开启" / "关闭" / ""（该屏不支持 HDR 或查询失败）
};

// 逐条活动显示路径查 HDR 状态（QueryDisplayConfig + DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO）。
//
// 为什么单独说：HDR 开启时面板跑在 HDR 亮度曲线上，而本工具调节的是**SDR 亮度**
// （DDC VCP 0x10 / WmiMonitorBrightness 都是这一档）。不把状态显示出来，用户会以为
// 「亮度滑块拖到最亮但画面还是那么暗」是程序坏了。
//
// 与 WMI 路径的关联靠 viewGdiDeviceName（形如 "\.\DISPLAY1"）—— 它与
// EnumDisplayMonitors 拿到的 MONITORINFOEX::szDevice 是同一个字符串，不需要再引入
// 一套映射规则。
std::vector<HdrState> query_hdr_states() {
  std::vector<HdrState> out;

  UINT32 path_count = 0;
  UINT32 mode_count = 0;
  // 最后那个 currentTopologyId 参数在 QDC_DATABASE_CURRENT 下才需要；
  // 这里查的是活动路径，传 nullptr 即可（新 SDK 才有这个参数，旧 SDK 是 5 参）。
  if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, nullptr, &mode_count, nullptr,
                         nullptr) != ERROR_SUCCESS) {
    return out;
  }
  if (path_count == 0) return out;

  std::vector<DISPLAYCONFIG_PATH_INFO> paths(path_count);
  std::vector<DISPLAYCONFIG_MODE_INFO> modes(mode_count);
  LONG rc = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(), &mode_count,
                               modes.data(), nullptr);
  if (rc == ERROR_INSUFFICIENT_BUFFER) {
    // 两次调用之间显示拓扑可能变了（热插拔）。重试一次；还失败就当作查不到。
    // 刻意不循环重试：拓扑抖动下死循环会把这条查询变成一个吃满 CPU 的循环。
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, nullptr, &mode_count, nullptr,
                           nullptr) != ERROR_SUCCESS) {
      return out;
    }
    paths.assign(path_count, DISPLAYCONFIG_PATH_INFO{});
    modes.assign(mode_count, DISPLAYCONFIG_MODE_INFO{});
    rc = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(), &mode_count,
                            modes.data(), nullptr);
  }
  if (rc != ERROR_SUCCESS) return out;

  for (const DISPLAYCONFIG_PATH_INFO& path : paths) {
    DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
    source.header.type = kDeviceInfoGetSourceName;
    source.header.size = sizeof(source);
    source.header.adapterId = path.sourceInfo.adapterId;
    source.header.id = path.sourceInfo.id;
    if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS) continue;
    if (source.viewGdiDeviceName[0] == L'\0') continue;

    HdrState state;
    state.device_name = to_utf8(source.viewGdiDeviceName);

    // advancedColor 的两个位：supported = 这块屏/这条路径支持 HDR，enabled = 当前已开启。
    // 都被系统策略强制关掉时（advancedColorForceDisabled）也归到「关闭」——
    // 对用户而言那仍然是「没开着」。
    DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO advanced{};
    advanced.header.type = kDeviceInfoGetAdvancedColor;
    advanced.header.size = sizeof(advanced);
    advanced.header.adapterId = path.targetInfo.adapterId;
    advanced.header.id = path.targetInfo.id;
    if (DisplayConfigGetDeviceInfo(&advanced.header) == ERROR_SUCCESS) {
      // 结构体尾部是匿名 union，位域直接挂在对象上（没有 advancedColorInfo 这一层）。
      if (advanced.advancedColorEnabled) {
        state.hdr = "开启";
      } else if (advanced.advancedColorSupported) {
        state.hdr = "关闭";
      }
      // 两个位都没置 = 这块屏 / 这条路径不支持 HDR：留空，界面显示「不支持」。
      // 调用失败（老系统、老驱动）同样是留空 —— 与「不支持」在界面上合并成「未知」，
      // 不去区分「查不到」和「确实不支持」，那对用户没有区别。
    }
    out.push_back(std::move(state));
  }
  return out;
}

// 把单屏结果转 MonitorBrightness。
MonitorBrightness make_entry(int index, HMONITOR hmon, const std::string& method,
                             int level, int max) {
  MonitorBrightness m;
  m.index = index;
  m.name = monitor_name(hmon);
  m.method = method;
  m.level = level;
  m.max = max;
  return m;
}

}  // namespace

// ───────────────────────── 对外接口 ─────────────────────────

int monitor_index_under_cursor() {
  POINT pt{};
  if (!GetCursorPos(&pt)) return -1;
  const auto monitors = enum_monitors();
  for (size_t i = 0; i < monitors.size(); ++i) {
    MONITORINFO info{sizeof(info)};
    if (!GetMonitorInfoW(monitors[i], &info)) continue;
    if (pt.x >= info.rcMonitor.left && pt.x < info.rcMonitor.right &&
        pt.y >= info.rcMonitor.top && pt.y < info.rcMonitor.bottom) {
      return static_cast<int>(i);
    }
  }
  // 光标落在屏与屏之间的空隙（多屏非矩形排列）时退回系统给出的最近屏。
  // 判据用**设备名**而不是 HMONITOR 相等：跨 API（MonitorFromPoint / EnumDisplayMonitors）
  // 拿到的句柄相等性依赖实现细节，设备名才是稳定标识。
  const HMONITOR nearest = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
  if (nearest == nullptr) return -1;
  MONITORINFOEXW want{};
  want.cbSize = sizeof(want);
  if (!GetMonitorInfoW(nearest, &want)) return -1;
  for (size_t i = 0; i < monitors.size(); ++i) {
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    if (GetMonitorInfoW(monitors[i], &info) && wcscmp(info.szDevice, want.szDevice) == 0) {
      return static_cast<int>(i);
    }
  }
  return -1;
}

bool monitor_off() {
  DWORD_PTR res = 0;
  // 广播给所有顶层窗口；SMTO_ABORTIFHUNG 避免某个无响应窗口把调用卡死。
  SendMessageTimeoutW(HWND_BROADCAST, WM_SYSCOMMAND, SC_MONITORPOWER, (LPARAM)2,
                      SMTO_ABORTIFHUNG | SMTO_NOTIMEOUTIFNOTHUNG, 2000, &res);
  return true;  // 广播不返回单窗成败，统一视为已下发
}

bool monitor_on() {
  DWORD_PTR res = 0;
  SendMessageTimeoutW(HWND_BROADCAST, WM_SYSCOMMAND, SC_MONITORPOWER, (LPARAM)-1,
                      SMTO_ABORTIFHUNG | SMTO_NOTIMEOUTIFNOTHUNG, 2000, &res);
  return true;
}

// 通道优先级：**有关联 WMI 实例的屏优先走 WMI，其余走 DDC/CI**。
//
// 为什么顺序不能反过来（内屏优先 WMI）：实测某些笔记本内屏上 dxva2 的 SetVCPFeature 会
// 返回 TRUE 却什么也没改（DDC 通道对 eDP 内屏并不真的可用），而 WMI 是唯一真正生效的路径
// —— 按「DDC 优先」写会拿到一个假的成功回执，随后 WMI 回退根本不会被执行，用户看到的就是
// 「提示成功、屏幕不变」。反过来，外接屏一般没有 WMI 实例，自然落到 DDC/CI，
// 两条通道互为兜底。
//
// 读与写必须用同一条通道：否则滑块上显示 DDC 读回的值、写入却走 WMI，
// 数值会在两个来源之间来回跳。
std::vector<MonitorBrightness> get_brightness() {
  const auto monitors = enum_monitors();
  const auto wmi = wmi_list_brightness();
  const auto wmi_map = map_wmi_to_monitors(monitors, wmi);
  std::vector<MonitorBrightness> out;
  out.reserve(monitors.size());

  for (size_t i = 0; i < monitors.size(); ++i) {
    const int wmi_index = i < wmi_map.size() ? wmi_map[i] : -1;
    if (wmi_index >= 0) {
      const auto& entry = wmi[static_cast<size_t>(wmi_index)];
      if (entry.current >= 0) {
        out.push_back(make_entry(static_cast<int>(i), monitors[i], "wmi", entry.current,
                                 entry.levels.empty() ? 100 : entry.levels.back()));
        continue;
      }
    }
    // 没有 WMI 实例（或 WMI 读不到值）：开一次 DDC/CI 通道（RAII 关闭）读。
    const PhysicalMonitors physical(monitors[i]);
    const DdcReading reading = ddc_read(physical);
    if (reading.ok) {
      out.push_back(make_entry(static_cast<int>(i), monitors[i], "ddc",
                               static_cast<int>(reading.level),
                               static_cast<int>(reading.max)));
      continue;
    }
    out.push_back(make_entry(static_cast<int>(i), monitors[i], "unsupported", -1, 100));
  }
  return out;
}

std::vector<MonitorInfo> list_monitor_info() {
  const auto monitors = enum_monitors();
  std::vector<MonitorInfo> out;
  out.reserve(monitors.size());
  if (monitors.empty()) return out;

  // ── 第一级来源：WMI（覆盖最好，缺的部分交给第二、三级）──
  // 三个类共用一个会话：每次 WmiSession 都要 ConnectServer，分三次等于把开销翻三倍。
  WmiSession session;
  std::vector<WmiMonitorId> ids;
  std::vector<WmiConnection> conns;
  std::vector<WmiBasicParams> basic;
  if (session.usable()) {
    IWbemServices* svc = session.services();
    ids = wmi_list_monitor_ids(svc);
    conns = wmi_list_connection_params(svc);
    basic = wmi_list_basic_display_params(svc);
  }
  const auto id_map = map_instances_to_monitors(
      monitors, ids, [](const WmiMonitorId& e) { return wmi_key_of(e.instance_name); });
  const auto conn_map = map_instances_to_monitors(
      monitors, conns, [](const WmiConnection& e) { return wmi_key_of(e.instance_name); });
  const auto basic_map = map_instances_to_monitors(
      monitors, basic, [](const WmiBasicParams& e) { return wmi_key_of(e.instance_name); });

  // ── 单一来源字段：视频接口只有 WMI，HDR 只有 QueryDisplayConfig ──
  const std::vector<HdrState> hdr_states = query_hdr_states();

  for (size_t i = 0; i < monitors.size(); ++i) {
    MonitorInfo info;
    info.index = static_cast<int>(i);

    // ── Win32 侧：设备名、硬件 ID、设备实例键、内部名称 ──
    const MonitorDeviceIds ids_win = monitor_device_ids(monitors[i]);
    info.device_name = ids_win.device_name;
    info.device_id = to_utf8(ids_win.device_id);
    info.device_key = to_utf8(ids_win.device_key);

    std::string gdi_device_name;  // "\\.\DISPLAY1"，与 HDR 查询结果配对用
    {
      MONITORINFOEXW mon{};
      mon.cbSize = sizeof(mon);
      if (GetMonitorInfoW(monitors[i], &mon)) gdi_device_name = to_utf8(mon.szDevice);
    }

    // 内部名称走 DDC/CI 通道：GetPhysicalMonitorsFromHMONITOR 已经把描述符带回来了，
    // 这里只是读一下，不做任何 VCP 读写（不碰 0x10，不会有 DDC 总线上的阻塞）。
    // 它同时是第三级来源里的「型号」候选 —— 厂商写进 DDC 描述符的名字往往就是商品名。
    monitor_info_math::Identity win32_source;
    const PhysicalMonitors physical(monitors[i]);
    if (!physical.empty()) {
      info.internal_name = to_utf8(physical.description(0));
      win32_source.model_name = info.internal_name;
    }

    // ── 第二级来源：注册表里的 EDID ──
    // WMI 掉了但 EDID 还在的情况很常见（显示器 OSD 里关掉 EDID 时，WMI 往往也跟着
    // 读不到友好名）。
    monitor_info_math::Identity edid_source;
    {
      unsigned char block[edid_math::kBaseBlockSize];
      if (read_registry_edid(ids_win.registry_subkey, block, sizeof(block))) {
        const edid_math::EdidInfo edid = edid_math::parse(block, sizeof(block));
        edid_source.model_name = edid.model_name;
        edid_source.manufacturer = edid.manufacturer;
        edid_source.product_code = edid.product_code;
        edid_source.serial = edid.serial;
        edid_source.width_cm = edid.width_cm;
        edid_source.height_cm = edid.height_cm;
      }
    }

    // ── 三级来源按优先级逐字段回退 ──
    monitor_info_math::Identity merged;
    std::vector<monitor_info_math::Identity> sources;
    sources.reserve(3);
    const size_t id_idx = index_of(id_map, i);
    if (id_idx < ids.size()) {
      monitor_info_math::Identity wmi_source = ids[id_idx].identity;
      const size_t basic_idx = index_of(basic_map, i);
      if (basic_idx < basic.size()) {
        wmi_source.width_cm = basic[basic_idx].width_cm;
        wmi_source.height_cm = basic[basic_idx].height_cm;
      }
      sources.push_back(std::move(wmi_source));
    }
    sources.push_back(std::move(edid_source));
    sources.push_back(std::move(win32_source));
    monitor_info_math::merge_sources(merged, sources);

    info.manufacturer = merged.manufacturer;
    info.serial = merged.serial;
    info.width_cm = merged.width_cm;
    info.height_cm = merged.height_cm;
    // 型号最后才兜底：先合并三级来源里的型号名，全空了才用「厂商 + 产品代码」拼一个。
    info.model_name = merged.model_name.empty() ? monitor_info_math::fallback_model(merged)
                                                 : merged.model_name;

    const size_t conn_idx = index_of(conn_map, i);
    if (conn_idx < conns.size()) info.connection = conns[conn_idx].connection;

    for (const HdrState& hdr : hdr_states) {
      if (hdr.device_name == gdi_device_name) {
        info.hdr = hdr.hdr;
        break;
      }
    }

    out.push_back(std::move(info));
  }
  return out;
}

static std::vector<MonitorBrightness> set_brightness_impl(int level, int monitor_index,
                                                          const std::string* expected_name) {
  const auto monitors = enum_monitors();
  const auto wmi = wmi_list_brightness();
  const auto wmi_map = map_wmi_to_monitors(monitors, wmi);
  std::vector<MonitorBrightness> out;
  if (monitors.empty()) return out;

  const int percent = std::clamp(level, 0, 100);
  std::vector<size_t> targets;
  if (expected_name) {
    if (expected_name->empty()) return out;
    for (size_t i = 0; i < monitors.size(); ++i) {
      if (monitor_name(monitors[i]) == *expected_name) targets.push_back(i);
    }
  } else if (monitor_index >= 0 && static_cast<size_t>(monitor_index) < monitors.size()) {
    targets.push_back(static_cast<size_t>(monitor_index));
  } else {
    for (size_t i = 0; i < monitors.size(); ++i) targets.push_back(i);
  }

  for (const size_t i : targets) {
    const int wmi_index = i < wmi_map.size() ? wmi_map[i] : -1;
    if (wmi_index >= 0) {
      const auto& entry = wmi[static_cast<size_t>(wmi_index)];
      if (wmi_set(entry, percent)) {
        out.push_back(make_entry(static_cast<int>(i), monitors[i], "wmi", percent,
                                 entry.levels.empty() ? 100 : entry.levels.back()));
        continue;
      }
    }
    const PhysicalMonitors physical(monitors[i]);
    if (!physical.empty()) {
      const DdcReading reading = ddc_read(physical);
      // 上限取实测值（有位宽不是 0~100 的固件）；读不出来时按 0~100 直接下发。
      const int max = reading.ok ? static_cast<int>(reading.max) : 100;
      const DWORD raw = static_cast<DWORD>(math::percent_to_raw(percent, 0, max));
      if (ddc_write(physical, reading, raw)) {
        // 回记**实际写入的原始档位**而不是请求的百分比：level 的语义必须在读写两侧一致
        // （见 display.h），否则这条结果落到界面时会被当成设备真值 —— 在这块 0~255 的屏上
        // 「拖到 50%」会显示成 20%，下一次刷新再跳回真值。固件可能把档位吸附到邻近值，
        // 回读一次能拿到准确值，但那要多付一次 DDC 往返（单次数百毫秒），不值得。
        out.push_back(
            make_entry(static_cast<int>(i), monitors[i], "ddc", static_cast<int>(raw), max));
        continue;
      }
    }
    out.push_back(make_entry(static_cast<int>(i), monitors[i], "unsupported", -1, 100));
  }
  return out;
}

std::vector<MonitorBrightness> set_brightness(int level, int monitor_index) {
  return set_brightness_impl(level, monitor_index, nullptr);
}

std::vector<MonitorBrightness> set_brightness_for_monitor(int level, const std::string& name) {
  return set_brightness_impl(level, -1, &name);
}

// powercfg 经管道输出的是 OEM/ANSI 代码页（中文系统为 GBK）字节，界面按 UTF-8 绘制。
// 不转码直接塞进 std::string 会显示成一串替换字符（用户实测乱码）。
static std::string oem_to_utf8(const std::string& in) {
  if (in.empty()) return in;
  for (const UINT cp : {static_cast<UINT>(CP_OEMCP), static_cast<UINT>(CP_ACP)}) {
    const int wn = ::MultiByteToWideChar(cp, 0, in.data(), static_cast<int>(in.size()), nullptr, 0);
    if (wn <= 0) continue;
    std::wstring w(static_cast<std::size_t>(wn), L'\0');
    if (::MultiByteToWideChar(cp, 0, in.data(), static_cast<int>(in.size()), w.data(), wn) <= 0) {
      continue;
    }
    const int un =
        ::WideCharToMultiByte(CP_UTF8, 0, w.data(), wn, nullptr, 0, nullptr, nullptr);
    if (un <= 0) continue;
    std::string out(static_cast<std::size_t>(un), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, w.data(), wn, out.data(), un, nullptr, nullptr);
    return out;
  }
  return in;
}

PowerDiagnose diagnose_power() {
  PowerDiagnose d;
  // 空闲时长
  LASTINPUTINFO li{sizeof(li)};
  if (GetLastInputInfo(&li)) {
    const DWORD tick = GetTickCount();
    // 处理回绕（49.7 天）：取差值的无符号饱和。
    d.idle_ms = static_cast<int>(tick - li.dwTime);
  }

  // powercfg /requests：捕获 stdout 解析 DISPLAY/SYSTEM/AWAYMODE 段。
  WCHAR cmd[] = L"powercfg.exe /requests";
  SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
  HANDLE out_r = nullptr, out_w = nullptr;
  if (CreatePipe(&out_r, &out_w, &sa, 0)) {
    STARTUPINFOW si{sizeof(si)};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = out_w;
    si.hStdError = out_w;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(nullptr, cmd, nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
                       nullptr, &si, &pi)) {
      CloseHandle(out_w);
      std::string buf;
      char chunk[1024];
      DWORD read = 0;
      while (ReadFile(out_r, chunk, sizeof(chunk), &read, nullptr) && read > 0) {
        buf.append(chunk, read);
      }
      WaitForSingleObject(pi.hProcess, 5000);
      CloseHandle(pi.hProcess);
      CloseHandle(pi.hThread);
      // 先按代码页转成 UTF-8（否则中文全是乱码），再截断到 4KB（尽量切在整行处）。
      std::string text = oem_to_utf8(buf);
      if (text.size() > 4096) {
        const std::size_t nl = text.rfind('\n', 4096);
        text.resize(nl == std::string::npos ? 4096 : nl);
      }
      d.requests = std::move(text);
      d.ok = true;
    }
    CloseHandle(out_r);
  }
  return d;
}

nlohmann::json monitors_to_json(const std::vector<MonitorBrightness>& monitors) {
  nlohmann::json arr = nlohmann::json::array();
  for (const auto& m : monitors) {
    arr.push_back({
        {"index", m.index},
        {"name", m.name},
        {"level", m.level},
        {"max", m.max},
        {"method", m.method},
    });
  }
  return arr;
}

}  // namespace display
