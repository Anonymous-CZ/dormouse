// 「唤醒定时器电源策略」的判定纯逻辑（不 include <windows.h>，可由 test_wake_policy
// 独立链接回归）。
//
// 为什么必须有这一层：`powercfg /waketimers` 能列出定时器，**不等于**固件会照它上电。
// 真正决定「到点醒不醒」的是当前电源方案的 RTCWAKE（允许使用唤醒定时器）：
//   0 禁用       → 任何唤醒定时器都不会唤醒机器；
//   1 启用       → 全部唤醒定时器都会唤醒；
//   2 仅限重要的唤醒计时器 → 只保证「重要」唤醒计时器（计划任务勾了「唤醒计算机运行此任务」）。
// 本程序有**两条**唤醒通路（3.38.0 起）：
//   · 用户态 waitable timer（+ fResume）—— 能唤醒**睡眠（S3）**，但唤不醒**休眠（S4）**；
//   · 任务计划程序任务（勾了「唤醒计算机运行此任务」，见 wake_rtc.h）—— 系统为它设置
//     硬件 RTC 闹钟，**休眠也能回来**，且它本身就是「重要」唤醒计时器。
// 所以 2 只影响用户态那条通路（在「仅限重要」下会被拦掉），0 则两条都不通。
// 2026-09 实机复现：AC=2 时休眠后不醒，改成 1 立刻正常。
//
// 另两条容易漏的：
//   · RTCWAKE 是 **AC/DC 两套独立值** —— 笔记本插电成功不代表拔电成功（实测本机 AC=1、DC=0），
//     只看方案名或只看交流值都会漏报，必须按当前供电方式取对应那个值；
//   · 从下发休眠到固件真正断电本身要 30~60 秒（写 hiberfil），唤醒时刻若离现在太近，
//     闹钟可能已经是「过去时刻」而不再被布防（同一次实机排查里踩到的第二个坑）。
#pragma once

#include <cstdint>
#include <string>

namespace wake_policy {

// RTCWAKE 的取值（就是 powercfg /q SCHEME_CURRENT SUB_SLEEP RTCWAKE 报的索引）。
enum class Setting { Unknown = -1, Disabled = 0, Enabled = 1, ImportantOnly = 2 };

// 一次查询的解析结果。ok=false 表示没读到（powercfg 失败 / 输出无法解析）。
struct Raw {
  bool ok = false;
  Setting ac = Setting::Unknown;
  Setting dc = Setting::Unknown;
};

// 当前供电方式（GetSystemPowerStatus 的 ACLineStatus）。
enum class Supply { Ac, Dc, Unknown };

inline Supply supply_from_ac_line_status(unsigned char status) {
  if (status == 1) return Supply::Ac;
  if (status == 0) return Supply::Dc;
  return Supply::Unknown;
}

namespace detail {

inline bool is_hex_digit(char c) {
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

inline unsigned hex_value_of(char c) {
  if (c >= '0' && c <= '9') return static_cast<unsigned>(c - '0');
  if (c >= 'a' && c <= 'f') return static_cast<unsigned>(c - 'a' + 10);
  return static_cast<unsigned>(c - 'A' + 10);
}

inline Setting to_setting(unsigned v) {
  switch (v) {
    case 0: return Setting::Disabled;
    case 1: return Setting::Enabled;
    case 2: return Setting::ImportantOnly;
    default: return Setting::Unknown;
  }
}

}  // namespace detail

// 解析 `powercfg /q SCHEME_CURRENT SUB_SLEEP RTCWAKE` 的 stdout。
//
// 输出是**本地化**的（中文「当前交流电源设置索引: 0x00000001」/ 英文 "Current AC Power
// Setting Index: 0x00000001"），所以不按字面匹配，只按「0x 前缀的十六进制数」按出现顺序
// 收集：第一个是交流、第二个是直流。该子命令的输出里恰好只有这两个 0x 值（「可能的设置索引」
// 是十进制、GUID 里没有 0x 前缀），因此这个判定与系统语言无关。
//
// 收集不满 2 个一律 ok=false —— 宁可显示「未取到」，也不要按默认值编造一个「一切正常」的
// 结论（这正是本功能要避免的那类误判）。
inline Raw parse_query(const std::string& out) {
  Raw r;
  unsigned values[2] = {0, 0};
  int found = 0;
  size_t pos = 0;
  while (found < 2) {
    const size_t at = out.find("0x", pos);
    if (at == std::string::npos) break;
    size_t i = at + 2;
    unsigned v = 0;
    size_t digits = 0;
    while (i < out.size() && detail::is_hex_digit(out[i]) && digits < 8) {
      v = v * 16 + detail::hex_value_of(out[i]);
      ++i;
      ++digits;
    }
    pos = i;  // 无论是否取到数字都要前进，否则 "0x" 后面没有数字时会原地打转
    if (digits == 0) continue;
    values[found++] = v;
  }
  if (found < 2) return r;
  r.ac = detail::to_setting(values[0]);
  r.dc = detail::to_setting(values[1]);
  r.ok = true;
  return r;
}

// 严重度。Unknown 是「没读到/读不懂」——它**不是**「正常」，但不该报成故障去吓用户。
enum class Level { Unknown, Ok, WarnImportantOnly, DangerDisabled };

// 展示用结论（文案集中在这里，与 gui/program_toast_rules.h 同一约定：跨页/跨入口只写一份）。
//
// 四个文案字段刻意都带非空默认值：UiState 里那份默认构造的 Advice 就是「还没探测」的展示态
// （进入唤醒页到结果回来之间，以及后台执行器未启动的 --screenshot 路径），空文案会画出一条
// 只剩图标和按钮的空白 InfoBar —— 离屏截图上和「还没加载」一模一样，肉眼根本看不出是 bug。
struct Advice {
  Level level = Level::Unknown;
  Setting effective = Setting::Unknown;  // 当前供电方式下生效的那个索引
  Supply supply = Supply::Unknown;
  bool needs_fix = false;  // true = 建议改策略（按钮文案与复制内容随之切换）
  const char* title = "唤醒定时器电源策略未读取";
  const char* desc = "进入本页自动读取；也可点右侧复制查询命令。";
  const char* button = "复制查询命令";
};

inline Advice evaluate(const Raw& raw, Supply supply) {
  Advice a;
  a.supply = supply;

  if (!raw.ok) {
    a.title = "未取到唤醒定时器策略";
    a.desc = "点右侧按钮复制查询命令，在管理员终端执行。";
    a.button = "复制查询命令";
    return a;
  }

  // 供电方式未知时按交流值判定：取不到 ACLineStatus 的场合（异常驱动/虚拟机）不会因为
  // 拿不准就漏报交流侧的真实问题，也不会拿电池值凭空报警。
  const bool on_battery = supply == Supply::Dc;
  const Setting eff = on_battery ? raw.dc : raw.ac;
  a.effective = eff;

  switch (eff) {
    case Setting::Disabled:
      a.level = Level::DangerDisabled;
      a.needs_fix = true;
      a.title = on_battery ? "电池供电下唤醒定时器已禁用" : "唤醒定时器已被禁用";
      a.desc = "到点不会唤醒。点右侧按钮复制修复命令。";
      a.button = "复制修复命令";
      break;
    case Setting::ImportantOnly:
      a.level = Level::WarnImportantOnly;
      a.needs_fix = true;
      a.title = "“仅限重要”策略只拦得住用户态定时器";
      a.desc = "任务计划程序的 RTC 唤醒不受影响，建议改为“启用”让两条通路都通。";
      a.button = "复制修复命令";
      break;
    case Setting::Enabled:
      a.level = Level::Ok;
      a.title = on_battery ? "唤醒定时器已启用（电池供电）" : "唤醒定时器已启用";
      a.desc = "可用 powercfg /waketimers 验证注册。";
      a.button = "复制命令";
      break;
    case Setting::Unknown:
      a.title = "未识别唤醒定时器策略取值";
      a.desc = "点右侧按钮复制查询命令，在管理员终端执行。";
      a.button = "复制查询命令";
      break;
  }
  return a;
}

// 查询「允许使用唤醒定时器」本身（拿不准时的自查命令）。
inline constexpr const char* kQueryCommand = "powercfg /q SCHEME_CURRENT SUB_SLEEP RTCWAKE";

// 验证定时器是否注册成功。注意它**只能**证明注册成功，不能证明会唤醒。
inline constexpr const char* kVerifyCommand = "powercfg /waketimers";

// 修复命令：把启用值同时写到交流与直流，再激活方案。
// 三行一起粘贴即可（PowerShell 会逐行执行）；改电源策略需要**管理员**终端，
// 所以这里只负责复制，不做提权自改（非管理员进程执行会直接报权限错误）。
inline constexpr const char* kFixCommand =
    "powercfg /setacvalueindex SCHEME_CURRENT SUB_SLEEP RTCWAKE 1\n"
    "powercfg /setdcvalueindex SCHEME_CURRENT SUB_SLEEP RTCWAKE 1\n"
    "powercfg /setactive SCHEME_CURRENT";

// 要复制给用户的命令：需要修复时给修复命令，正常时给验证命令，没读到给查询命令。
inline std::string copy_command(const Advice& a) {
  switch (a.level) {
    case Level::Ok: return kVerifyCommand;
    case Level::WarnImportantOnly:
    case Level::DangerDisabled: return kFixCommand;
    default: return kQueryCommand;  // Unknown：先让用户能自查
  }
}

// 唤醒时刻是否离现在过近（不足 2 分钟）。
// 判据来源：从下发休眠到固件断电要写 hiberfil（本机 32GB 内存 / 13.7GB hiberfil.sys，
// 约 30~60 秒），唤醒时刻若落在落盘完成之前，闹钟就是「过去时刻」，固件不会再布防。
inline constexpr int64_t kMinLeadMs = 2 * 60 * 1000;

inline bool too_close_to_suspend(int64_t due_ms, int64_t now_ms) {
  return due_ms - now_ms < kMinLeadMs;
}

}  // namespace wake_policy
