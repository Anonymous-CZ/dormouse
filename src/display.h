// 显示控制：临时息屏 / 恢复、亮度调节、待机阻止诊断。
//
// 设计要点（与 volume.cpp 一致的手工 FFI 取向，零第三方绑定依赖）：
//  - 息屏/恢复：user32 SendMessageTimeout(HWND_BROADCAST, WM_SYSCOMMAND, SC_MONITORPOWER)。
//  - 亮度：**有关联 WMI 实例的屏（笔记本内屏）走 WMI，其余（外接屏）走 DDC/CI**，
//           两条通道互为兜底，读与写始终用同一条。
//           · WMI：root\wmi 的 WmiMonitorBrightnessMethods.WmiSetBrightness，
//             签名必须从类对象取（实例上 GetMethod 会返回 WBEM_E_ILLEGAL_OPERATION），
//             且要检查方法 ReturnValue；实例按显示器设备实例名关联到具体屏幕。
//           · DDC/CI：通道内先读写低层 VCP 0x10（MCCS Luminance），失败再用 dxva2 高层
//             Get/SetMonitorBrightness 兜底 —— 高层 API 要求显示器上报 MCCS capability 串，
//             很多屏不给，于是会误判「不支持」，而低层 VCP 实际可用（Twinkle Tray /
//             Monitorian 走的正是低层 VCP）；写不要求先读成功（只写不读的固件）。
//           逐 HMONITOR 枚举，物理显示器按系统报出的数量整组打开。
//  - 诊断：powercfg /requests 解析（DISPLAY/SYSTEM/AWAYMODE 段）+ GetLastInputInfo 空闲时长。
//  - 全部在交互用户会话内调用（本工具 onlogon 启动即满足）；Session 0 服务下会失效。
#pragma once

#include <algorithm>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

#include "display_math.h"

namespace display {

// 单屏亮度快照。
struct MonitorBrightness {
  int index = -1;    // 与 EnumDisplayMonitors 枚举顺序一致
  std::string name;  // 设备名尾段（GetMonitorInfo 的 szDevice："\\.\DISPLAY1" → "DISPLAY1"）
  // 设备值，语义随通道固定（读与写同一条通道，读到的和写进去的是同一个量纲）：
  //   - "ddc"：VCP 0x10 的原始档位，上限见 max（多数固件是 0~100，也有 0~255 的）；
  //   - "wmi"：WmiMonitorBrightness.CurrentBrightness，本身就是 0~100 的百分比；
  //   - "unsupported" / 读不到：-1。
  // 界面要以**百分比**展示时一律走下面的 brightness_percent()，不要直接读 level。
  int level = -1;
  int max = 100;       // 该通道的上限（DDC 的原始档位上限；WMI 为档位数组最大值）
  std::string method;  // "ddc" | "wmi" | "unsupported"
};

// ─── 屏幕身份信息（3.18.0「屏幕信息」展开块，3.18.1 起多来源融合） ───
//
// 只放「这块屏是谁」的信息，**不含任何亮度字段**：亮度通道 / 原始档位 / 上限都在
// MonitorBrightness 里，界面按 index 与 MonitorInfo 配对即可。
//
// 为什么不把亮度也塞进来、一次读全：那样每次展开屏幕信息都会顺带跑一轮 DDC 读取
// （单屏可阻塞数百毫秒），而这次交互根本不需要新的亮度值；同一个页面上也会出现
// 「滑块读数来自 A 处、信息块来自 B 处」两个来源，数值不一致时无从判断该信谁。
struct MonitorInfo {
  int index = -1;  // 与 MonitorBrightness::index 同一个 index 空间（EnumDisplayMonitors 顺序）
  std::string device_name;    // 系统设备名尾段，如 "DISPLAY1"
  std::string model_name;     // 型号：WMI 友好名 → EDID 名称 → DDC 描述符 → 厂商+产品代码
  std::string manufacturer;   // 制造商：WMI ManufacturerName → EDID 三字母厂商码
  std::string internal_name;  // PHYSICAL_MONITOR::szPhysicalMonitorDescription（DDC 通道内部名）
  std::string serial;         // 序列号：WMI SerialNumberID → EDID 0xFF 文本 → EDID 32 位数字
  std::string device_id;      // EnumDisplayDevicesW 的 DeviceID（硬件 ID）
  std::string device_key;     // EnumDisplayDevicesW 的 DeviceKey（设备实例键）
  std::string connection;     // "HDMI" / "DisplayPort" / "VGA" / "DVI" / ""（未知）
  int width_cm = 0;           // 面板物理宽度，0 = 未知
  int height_cm = 0;          // 面板物理高度，0 = 未知
  std::string hdr;            // "开启" / "关闭" / ""（该屏不支持或查不到 HDR 状态）
  // 降级约定：空串 / 0 一律表示「未知」，由界面就地显示「未知」，整块不失败。
  // 这类缺失是常态而非异常：EDID 可能被显示器 OSD 关掉、虚拟显示器 / 远程桌面会话没有
  // 物理设备、非WMI 驱动的机器查不到 WmiMonitor* 类。
  //
  // 身份字段由三级来源逐字段回退合成（WMI → 注册表 EDID → Win32/DDC），
  // 规则见 monitor_info_math.h；视频接口与 HDR 只有单一来源，因此查不到就是查不到，
  // 不做任何推测。
};

// 该屏是否真的支持亮度调节：method 为 "unsupported" 或 level 读不到（-1）即不支持。
// 判断只依赖数据本身，放在这里让 GUI 各层（页面 / 后台执行器 / 结果落地）共用一份，
// 避免三处各写一遍阈值把「不支持」误判成「支持」。
inline bool is_brightness_supported(const MonitorBrightness& monitor) {
  return monitor.method != "unsupported" && monitor.level >= 0;
}

// 该屏亮度的界面百分比（0~100）；-1 = 读不到 / 不支持（由调用方决定怎么呈现）。
//
// 这是「设备值 → 界面值」的唯一入口：DDC 的原始档位必须按 max 换算成百分比，
// 直接把 level 当百分比显示的表现是「拖到 50% 却显示 128%、下次刷新又跳回去」
// （0~255 位宽的固件），而 WMI 的 level 本身就是百分比、再换算一次反而会缩水。
inline int brightness_percent(const MonitorBrightness& monitor) {
  if (!is_brightness_supported(monitor)) return -1;
  if (monitor.method == "wmi") return std::clamp(monitor.level, 0, 100);
  return math::raw_to_percent(monitor.level, 0, monitor.max);
}

// 整组里是否有至少一块屏支持亮度调节。
inline bool any_brightness_supported(const std::vector<MonitorBrightness>& monitors) {
  for (const auto& monitor : monitors) {
    if (is_brightness_supported(monitor)) return true;
  }
  return false;
}

// 把一份「只含本次操作涉及的屏」的结果按 index 合并进全量列表：命中即整条替换，
// 未命中则追加，最后按 index 升序重排。
//
// 为什么需要它：set_brightness(单块屏) 的返回值只含被操作的那一块屏，而 GUI 的
// dp.monitors 是「全部屏」的展示真源（显示页的多屏选择器、面板的逐屏行、选中屏亮度
// 计算都按下标取值）。若把部分结果整表覆盖上去，一次单屏亮度下发就会让列表从 N 块
// 收缩成 1 块 —— 表现是面板上少一条亮度行、显示页多屏选择器塌陷，要等下一次全量
// 刷新才恢复。只有全量真值（刷新）才允许整体替换，以便如实反映拔屏 / 会话切换。
inline void merge_monitor_brightness(std::vector<MonitorBrightness>& into,
                                     const std::vector<MonitorBrightness>& patch) {
  for (const auto& entry : patch) {
    const auto it = std::find_if(
        into.begin(), into.end(),
        [&entry](const MonitorBrightness& existing) { return existing.index == entry.index; });
    if (it == into.end()) {
      into.push_back(entry);  // 第一次读到的屏：追加
    } else {
      *it = entry;  // 已知的屏：整条更新（亮度 / 屏名 / 通道都可能变）
    }
  }
  // 追加会破坏「vector 下标 == MonitorBrightness::index」这条调用方依赖的约定，
  // 按 index 重排兜住（屏数是个位数，代价可忽略；已有序时排序是空操作）。
  std::sort(into.begin(), into.end(),
            [](const MonitorBrightness& a, const MonitorBrightness& b) { return a.index < b.index; });
}

// 息屏（关闭所有显示器）。返回是否成功下发广播。
bool monitor_off();

// 恢复（点亮所有显示器）。
bool monitor_on();

// 光标所在屏在 enum_monitors() 枚举序中的下标 —— 与 MonitorBrightness::index 是同一个
// index 空间（set_brightness 的 monitor_index 参数、MonitorBrightness::index 都用它）。
// 没有可用显示器时返回 -1。
//
// 必须复用 display.cpp 里那一次枚举：另写一份 MonitorFromPoint + 自己编号迟早与
// MonitorBrightness::index 漂移，表现是「界面/浮层显示的是别块屏的亮度」。
int monitor_index_under_cursor();

// 读取各屏亮度。无显示器或全部不支持时返回空 vector。
std::vector<MonitorBrightness> get_brightness();

// 采集各屏的身份信息（设备名 / 型号 / 内部名 / 序列号 / 硬件 ID / 视频接口 / 物理尺寸）。
//
// 与 get_brightness 的分工：这里**一次 DDC/WMI 读写都不做**，只有枚举与 WMI 查询
// （root\wmi 的 WmiMonitorID / WmiMonitorConnectionParams / WmiMonitorBasicDisplayParams
// 共用一个 WMI 会话），因此可以在显示页展开时随手调用，不必担心阻塞 UI。
// 查不到的字段留空（见 MonitorInfo 的降级约定），函数本身不失败。
std::vector<MonitorInfo> list_monitor_info();

// 设置亮度。level 0~100（内部 clamp）；monitor_index<0 表示全部屏，否则仅作用于
// 第 monitor_index 屏。
// 返回**本次操作涉及的屏**（monitor_index<0 时即全部屏）——与 get_brightness 的
// 「全量真值」不同构，落到展示层时须按 index 合并（见 merge_monitor_brightness）。
std::vector<MonitorBrightness> set_brightness(int level, int monitor_index = -1);

// 按系统设备名找回快照里的屏。目标不存在时返回空，避免旧枚举下标写错其它屏。
std::vector<MonitorBrightness> set_brightness_for_monitor(int level, const std::string& name);

// 待机阻止诊断结果。
struct PowerDiagnose {
  bool ok = false;
  std::string requests;  // powercfg /requests 输出（已截断）
  int idle_ms = 0;       // 距上次用户输入的空闲时长
};

PowerDiagnose diagnose_power();

// 便捷 JSON 化（供 exec_remote_command 直接塞进 ack）。
nlohmann::json monitors_to_json(const std::vector<MonitorBrightness>& monitors);

}  // namespace display
