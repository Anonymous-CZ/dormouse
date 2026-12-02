#include "metrics_acpi_temp.h"

#include "metrics_math.h"
#include "wmi_lite.h"

namespace metrics {
namespace acpi_temp {

namespace {

// root\wmi 的热区类是本地提供者，毫秒级到百毫秒级就该返回；给 2 秒足够宽松，
// 又不至于让采样线程被异常机器拖住（与 display.cpp 的屏幕信息查询同一取值）。
constexpr long kWmiTimeoutMs = 2000;

// 当前进程是否以管理员（提升）身份运行。
//
// 为什么这个判断是必须的：实测（Xiaomi TM1801 / Win10 19045）同一台机器
// **非提升时 `MSAcpi_ThermalZoneTemperature` 返回 0 个实例、提升后返回 2 个**，
// 而两次查询都不会报错。若不做区分，界面只能笼统说「本机读不到」，
// 用户会以为自己的机器不支持 —— 而实际上只要以管理员启动就能读到。
bool is_elevated() {
  HANDLE token = nullptr;
  if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token) == FALSE) return false;
  TOKEN_ELEVATION elevation{};
  DWORD returned = sizeof(elevation);
  const bool ok =
      GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &returned) != FALSE;
  CloseHandle(token);
  return ok && elevation.TokenIsElevated != 0;
}

}  // namespace

Reading read() {
  Reading out;

  // 每次查询都新建一次会话：采样线程按 3 秒节流调用，量级远低于亮度那几条链路，
  // 不值得为省一次 ConnectServer 去维护长连接（长连接的失效处理反而更容易出错）。
  wmi_lite::Session session;
  if (!session.usable()) {
    out.unavailable_reason = "无法连接 WMI（root\\wmi）";
    return out;
  }

  bool found = false;
  int highest = 0;
  wmi_lite::for_each_instance(session.services(), L"MSAcpi_ThermalZoneTemperature", kWmiTimeoutMs,
                              [&found, &highest](IWbemClassObject* obj) {
                                const long long raw = wmi_lite::int_field(obj, L"CurrentTemperature");
                                if (raw < 0) return;
                                int celsius = 0;
                                // 双口径换算（0.1K 与 0.1℃）：不合理的读数直接跳过，
                                // 绝不会把一个假温度带到上层去驱动强制休眠。
                                if (!metrics_math::acpi_celsius_from_raw(static_cast<long>(raw), celsius)) {
                                  return;
                                }
                                if (!found || celsius > highest) {
                                  highest = celsius;
                                  found = true;
                                }
                              });

  if (!found) {
    // 两种「读不到」的原因完全不同，文案必须分开：
    //   · 非提升 → 权限问题，以管理员启动即可（实测本机就是这样）；
    //   · 提升后仍读不到 → 固件没映射热区，换机器也没用。
    out.unavailable_reason = is_elevated()
                                 ? "本机固件未映射 ACPI 热区温度（该数据不可得）"
                                 : "CPU 温度需要管理员权限（以管理员身份启动后即可读取）";
    return out;
  }
  out.valid = true;
  out.celsius = highest;
  return out;
}

}  // namespace acpi_temp
}  // namespace metrics
