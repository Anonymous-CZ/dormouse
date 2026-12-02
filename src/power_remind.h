// 计划「执行前提醒」的判定纯逻辑 + 提前量的唯一真源
// （不 include <windows.h>，可由 test_power_remind 独立链接回归）。
//
// 为什么单独成头：休眠 / 睡眠这类计划以前是「到点直接断电，一句话都没有」，用户根本来不及
// 反应。补上「到点前 N 秒提醒」之后，判定里有三个点错了都很难在开发机上发现：
//   1) 已提醒过没有标记 → 每秒一条通知，把后面的提醒全刷掉（提前量窗口内有几十拍）；
//   2) 关闭开关 / 提前量设 0 没有短路 → 用户关不掉这个提醒；
//   3) 到点后还在提醒 → 提醒与「正在进入休眠」两条通知打架，语义重复。
//
// 另一个职责是**提前量的跨线程真源**：设置页在 GUI 线程写，调度线程每 500ms 无锁读。
// 之所以放模块级原子量而不是塞进 gui::UiState：调度器属于非 GUI 层，不能反向依赖 GUI 状态
// （与 src/wake_keepawake.h 的 default_minutes 同一套做法）。
#pragma once

#include <atomic>
#include <cstdint>
#include <string>

namespace power_remind {

// 默认提前量 60 秒：给用户「看清提示 + 决定要不要取消」的时间，又不至于提前太久被忽略。
inline constexpr int kDefaultLeadSec = 60;

// 下限 5 秒：比这更短既看不清也来不及反应；上限 600 秒（10 分钟）：再长就成了长时间的常驻打扰。
inline constexpr int kMinLeadSec = 5;
inline constexpr int kMaxLeadSec = 600;

// 0 = 关闭该提醒（与设置页的「执行前提醒」开关等效，给手改配置的人一个显式关闭值）。
inline constexpr int kOffLeadSec = 0;

// 输入框文本 -> 秒数。只接受纯整数（容忍首尾空白）：0（关闭）或 [kMinLeadSec, kMaxLeadSec]。
// 其余一律 false（1~4 秒太短、超上限、非数字、超长数字都不入库），调用方应 Toast 提示。
inline bool parse_lead_sec(const std::string& text, int& sec) {
  const size_t begin = text.find_first_not_of(" \t\r\n");
  if (begin == std::string::npos) return false;
  const size_t end = text.find_last_not_of(" \t\r\n");
  int value = 0;
  for (size_t i = begin; i <= end; ++i) {
    const char c = text[i];
    if (c < '0' || c > '9') return false;
    value = value * 10 + (c - '0');
    if (value > kMaxLeadSec) return false;  // 越界即拒绝，顺带防溢出
  }
  if (value == kOffLeadSec) {
    sec = kOffLeadSec;
    return true;
  }
  if (value < kMinLeadSec || value > kMaxLeadSec) return false;
  sec = value;
  return true;
}

// 钳制规则（用于读取可能被手改过的配置文件）：
//   <= 0      -> 0（关闭）
//   1 ~ 4     -> 5（抬到下限）
//   > 600     -> 600
inline int normalize_lead_sec(int sec) {
  if (sec <= 0) return kOffLeadSec;
  if (sec < kMinLeadSec) return kMinLeadSec;
  if (sec > kMaxLeadSec) return kMaxLeadSec;
  return sec;
}

// 提前量开关（对应 config.toml 的 remindEnabled）。
inline std::atomic<bool> enabled_value{true};
// 提前量秒数（对应 config.toml 的 remindSec）。
inline std::atomic<int> lead_sec_value{kDefaultLeadSec};
// 仅调试开关（--debug-no-suspend）：为真时禁止真正调用 SetSuspendState。
inline std::atomic<bool> dry_run_value{false};

inline bool remind_enabled() { return enabled_value.load(std::memory_order_relaxed); }
inline void set_remind_enabled(bool on) {
  enabled_value.store(on, std::memory_order_relaxed);
}

inline int remind_lead_sec() { return lead_sec_value.load(std::memory_order_relaxed); }
inline void set_remind_lead_sec(int sec) {
  lead_sec_value.store(normalize_lead_sec(sec), std::memory_order_relaxed);
}

inline bool dry_run() { return dry_run_value.load(std::memory_order_relaxed); }
inline void set_dry_run(bool on) { dry_run_value.store(on, std::memory_order_relaxed); }

// 这一拍是否应为某条计划发「执行前提醒」。
// 契约：开关关闭 / 提前量 <= 0 -> false；已提醒过 -> false；已到点（due <= now）-> false
//       （那一拍该执行动作了，提醒已无意义）；仅当 0 < due - now <= lead*1000 时 true。
inline bool should_remind(bool enabled, int lead_sec, int64_t due_ms, int64_t now_ms,
                          bool reminded) {
  if (!enabled || reminded) return false;
  const int lead = normalize_lead_sec(lead_sec);
  if (lead <= kOffLeadSec) return false;
  if (due_ms <= now_ms) return false;
  return due_ms - now_ms <= static_cast<int64_t>(lead) * 1000;
}

}  // namespace power_remind
