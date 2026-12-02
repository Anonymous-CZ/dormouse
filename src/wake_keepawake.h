// 「定时唤醒后保持清醒」的判定纯逻辑（不 include <windows.h>，可由 test_wake_keepawake
// 独立链接回归）。
//
// 为什么要单独成文件：本功能把「RTC 唤醒定时器到点」这一事实，翻译成「接下来 N 分钟里
// 不许系统自己睡回去」。这段判定里有三个点错了都不会立刻暴露，但用户会实打实地踩到：
//   1) 时长 0 是用户的「关闭」意图，到点绝不能再启动（否则关不掉）；
//   2) 窗口一旦启动就要冻结结束时刻 —— 若每一拍（500ms）都按「到点」重新启动，
//      结束时刻会被无限后推，表现为「设置 10 分钟却一直不睡」；
//   3) 结束判定**不能**依赖「RTC 已触发」：唤醒定时器句柄在 due+60s 就被回收，而窗口
//      有 10 分钟，依赖它会让保持清醒状态粘住到进程退出。
//
// 另注：这里的「保持清醒」只阻止**空闲自动**睡眠/休眠（ES_SYSTEM_REQUIRED）。用户按
// 电源键/合盖，或程序自身的定时休眠计划、远程下发的立即休眠/睡眠仍照常执行 —— 那是显式
// 意图，不该被本功能拦下。
#pragma once

#include <atomic>
#include <cstdint>
#include <string>

namespace wake_keepawake {

// 默认时长：唤醒后 10 分钟不自动睡眠/休眠。10 分钟取「足够把开机后要跑的事做完」与
// 「不会长时间无谓耗电」的折中。
inline constexpr int kDefaultMinutes = 10;

// 上限 12 小时：防止手改配置文件写出离谱值（比如 100000）导致机器几乎再也不睡。
inline constexpr int kMaxMinutes = 720;

// 0 = 关闭该行为（默认值以外的显式关闭方式）。
inline constexpr int kOffMinutes = 0;

// 输入框文本 -> 分钟数。只接受纯整数（容忍首尾空白），其余一律 false：
// 空串、负数、小数、带单位后缀、超上限、超长数字（不得抛异常）。
// 调用方在 false 时应 Toast 提示且**不**写配置 —— 与设置页「拉取间隔」同款行为。
inline bool parse_minutes(const std::string& text, int& minutes) {
  const size_t begin = text.find_first_not_of(" \t\r\n");
  if (begin == std::string::npos) return false;
  const size_t end = text.find_last_not_of(" \t\r\n");
  int value = 0;
  for (size_t i = begin; i <= end; ++i) {
    const char c = text[i];
    if (c < '0' || c > '9') return false;
    value = value * 10 + (c - '0');
    // 越界即拒绝，顺带把中间值钉在 int 安全范围内（不会溢出成负数）。
    if (value > kMaxMinutes) return false;
  }
  minutes = value;
  return true;
}

// 钳制到 [0, kMaxMinutes]。用于读取可能被手改过的配置文件，或任何来自外部的整数。
inline int normalize_minutes(int minutes) {
  if (minutes < kOffMinutes) return kOffMinutes;
  if (minutes > kMaxMinutes) return kMaxMinutes;
  return minutes;
}

// 运行期默认时长（进程内单例）：设置页/GUI 线程写，调度线程无锁读。
// 之所以放模块级原子量而不是塞进 gui::UiState：调度器属于非 GUI 层，不能反向依赖 GUI 状态。
inline std::atomic<int> default_minutes_value{kDefaultMinutes};

inline int default_minutes() { return default_minutes_value.load(std::memory_order_relaxed); }

inline void set_default_minutes(int minutes) {
  default_minutes_value.store(normalize_minutes(minutes), std::memory_order_relaxed);
}

// 保持清醒窗口。active 期间直到 until_ms 为止，系统不会因空闲自动睡眠/休眠。
struct Window {
  bool active = false;
  int64_t until_ms = 0;
};

// 一拍（500ms 调度 tick）的判定结果。幂等：同一状态重复调用只会反复得到 None。
enum class Tick {
  None,   // 无状态变化
  Start,  // 刚启动 → 调用方置 ES_SYSTEM_REQUIRED
  Stop,   // 刚结束 → 调用方清除执行状态请求
};

// 判定一次调度 tick。wake_fired = 本程序布防的 RTC 唤醒定时器已到点且已触发
// （power::wake_timer_signaled），now_ms = 当前 epoch 毫秒。
inline Tick evaluate(bool wake_fired, int minutes, int64_t now_ms, Window& w) {
  // 先判结束：此后即使 wake_fired 已变 false（句柄被回收）也照样能收尾。
  if (w.active && now_ms >= w.until_ms) {
    w = Window{};
    return Tick::Stop;
  }
  if (w.active) return Tick::None;
  if (!wake_fired) return Tick::None;
  const int mins = normalize_minutes(minutes);
  if (mins <= kOffMinutes) return Tick::None;
  w.active = true;
  w.until_ms = now_ms + static_cast<int64_t>(mins) * 60000;
  return Tick::Start;
}

// 窗口是否仍在生效（now == until_ms 视为已结束，与 power_countdown 的
// `now >= deadline` 同款边界）。
inline bool is_active(const Window& w, int64_t now_ms) {
  return w.active && now_ms < w.until_ms;
}

// 剩余秒数（向上取整；未激活或已结束一律 0）。
// 向上取整是契约：刚启动要显示 600 秒而不是 599。
inline int remaining_seconds(const Window& w, int64_t now_ms) {
  if (!w.active) return 0;
  const int64_t remain = w.until_ms - now_ms;
  return remain > 0 ? static_cast<int>((remain + 999) / 1000) : 0;
}

}  // namespace wake_keepawake
