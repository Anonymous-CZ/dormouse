// 显示器身份信息的「多来源分级回退」纯逻辑（可单测）。
//
// 借鉴 Twinkle Tray 的策略（也是各亮度工具的通行做法）：显示器身份没有单一可靠来源，
// 靠**逐字段**回退把信息补齐 —— WMI 读不到型号就换注册表里的 EDID，EDID 也缺就退到
// Win32 的物理监视器描述符。关键在于「逐字段」而不是「逐来源」：一块屏很可能既有 EDID
// 厂商码、又没有型号名，若按来源整体切换，就会为了型号把已经拿到的序列号一起丢掉。
//
// 优先级（高 → 低，见 display.cpp 的 list_monitor_info）：
//   1. WMI：root\wmi 的 WmiMonitorID（友好名 / 厂商 / 产品代码 / 序列号）与
//      WmiMonitorBasicDisplayParams（物理尺寸）。覆盖最好，但依赖机器有可用的 WMI 提供者。
//   2. 注册表 EDID：HKLM\SYSTEM\CurrentControlSet\Enum\<设备>\Device Parameters\EDID。
//      WMI 掉了但 EDID 还在的情况很常见（EDID 被显示器 OSD 关掉时不走 WMI）。
//   3. Win32：DDC/CI 的 PHYSICAL_MONITOR 描述符与系统设备名。最弱但几乎总能拿到。
//
// 视频接口（HDR/HDMI/DP）与硬件 ID 没有第二来源，只取 WMI 与 EnumDisplayDevices ——
// 合成一个「看着像但其实猜的」接口名，比显示「未知」更坏。
#pragma once

#include <string>
#include <vector>

namespace monitor_info_math {

// 「占位名」：Windows 在认不出显示器时给出的通用名。它**不是**一个真实的型号，拿它
// 当型号显示出来（界面上正是 "Generic PnP Monitor"）比显示「未知」更糟—— 用户会以为
// 那就是型号。命中占位名时一律当作「这一级来源没给出」，让下一级来源补。
//
// 刻意用**逐字名单**而不是「含 generic 就算」：真实的型号里就有含这个词的
// （爱普生投影机的 "Generic Paper Monitor XL"、Generic Monitor 系列的杂牌屏），
// 按词根判会把它们连同真型号一起丢掉。名单同时收了中文译名，因为不同语言版本的
// Windows 给出的串不一样。
inline bool is_placeholder_name(const std::string& value) {
  if (value.empty()) return true;  // 空串同样是「没给」
  std::string norm;  // 裁掉首尾空白后转小写，便于逐字比对
  norm.reserve(value.size());
  for (const char ch : value) {
    if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') continue;
    norm.push_back(static_cast<char>((ch >= 'A' && ch <= 'Z') ? ch - 'A' + 'a' : ch));
  }
  static const char* const kPlaceholders[] = {
      "genericpnpmonitor", "genericmonitor",      "genericnon-pnpmonitor",
      "genericdisplaydevice", "genericpnpdisplay", "未知显示器",
      "通用即插即用监视器", "通用监视器",
  };
  for (const char* placeholder : kPlaceholders) {
    if (norm == placeholder) return true;
  }
  return false;
}
// 一块屏的身份字段。空串 / 0 一律表示「这一级来源没给出」，而不是「值就是空」。
struct Identity {
  std::string model_name;    // 型号/友好名
  std::string manufacturer;  // 厂商（WMI 厂商名或 EDID 三字母码）
  std::string product_code;  // 产品代码（WMI ProductCodeID 或 EDID 的 4 位十六进制）
  std::string serial;        // 序列号
  int width_cm = 0;          // 物理宽度
  int height_cm = 0;         // 物理高度
};

// 按 sources 给定的优先级从高到低**只填空位**：已经被高优先级来源填上的字段不再被覆盖。
//
// 逐字段判断而不是整块替换，是这份逻辑存在的全部理由：一块屏常见的状态是「WMI 给了序列号、
// 但友好名为空」，此时正确结果是「用低优先级的型号 + 高优先级的序列号」。
inline void merge_sources(Identity& target, const std::vector<Identity>& sources) {
  for (const Identity& src : sources) {
    if (target.model_name.empty() && !is_placeholder_name(src.model_name)) {
      target.model_name = src.model_name;
    }
    if (target.manufacturer.empty() && !src.manufacturer.empty()) {
      target.manufacturer = src.manufacturer;
    }
    if (target.product_code.empty() && !src.product_code.empty()) {
      target.product_code = src.product_code;
    }
    if (target.serial.empty() && !src.serial.empty()) target.serial = src.serial;
    // 尺寸按「成对」来取：只给出宽或只给出高视为该来源**没给尺寸**。
    // 半个尺寸既没法显示（"60 × 未知 cm"），又会挡住后面那一对完整尺寸，
    // 而把两级的半尺寸拼起来则等于造出一个从没被任何来源报过的组合。
    if (target.width_cm <= 0 || target.height_cm <= 0) {
      if (src.width_cm > 0 && src.height_cm > 0) {
        target.width_cm = src.width_cm;
        target.height_cm = src.height_cm;
      }
    }
  }
}

// 型号的最后一道兜底：三个零件（厂商 + 产品代码 + 产品名）能凑出多少算多少。
//
// 单独列出来是因为「型号」是用户最常问、也最容易整个查不到的字段：显示器 OSD 关掉
// EDID 友好名时，退化成「DEL 4021」也仍然比空白有信息量。
inline std::string fallback_model(const Identity& id) {
  if (!id.product_code.empty()) {
    return id.manufacturer.empty() ? id.product_code : id.manufacturer + " " + id.product_code;
  }
  return id.manufacturer;
}

}  // namespace monitor_info_math