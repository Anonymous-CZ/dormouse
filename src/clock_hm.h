// 「钟点 HH:MM」的解析 / 格式化唯一真源（纯逻辑，不 include <windows.h>，可独立链接测试）。
//
// 为什么单独成一层：同一套「HH:MM ↔ 一天中的分钟数」换算有多个使用方 —— 配置读写
// （settings_host 的 wakeRepeatAt）、唤醒调度（wake_repeat 的 next_due）、命令校验
// （commands::create_repeat_wake / submit_plan_form）、以及钟点选择面板
// （commands 的 PickTime 弹层：把选中的时/分格式化回 "HH:MM"）。
// 各写一份解析迟早漂移成「7:5 在 A 入口合法、在 B 入口非法」，这里收口成一份。
//
// 命名沿用原先写在 wake_repeat 里的 parse_hhmm / format_hhmm（wake_repeat.h 保留同名薄转发），
// 因此既有调用点与 test_wake_repeat 的用例零改动。
//
// 两条刻意保留的容忍/严格策略（都是用户可见行为，改动前先看这里）：
//   · 解析容忍首尾空白与 1 位小时/分钟（"7:5" → 07:05），因为输入框里手打的值不该被苛责；
//   · 解析**不接受** "HH:MM:SS"：本程序的钟点粒度就是分钟，多出来的秒只会被静默丢弃，
//     不如让用户改对（格式化永远输出 5 字符的 "HH:MM"）。
#pragma once

#include <string>

namespace clock_hm {

inline constexpr int kMinutesPerDay = 24 * 60;

// 钳制到 [0, kMinutesPerDay - 1]（读配置 / 收外部整数时用）。
inline int normalize_minute_of_day(int minute) {
  if (minute < 0) return 0;
  if (minute >= kMinutesPerDay) return kMinutesPerDay - 1;
  return minute;
}

// 解析 "HH:MM"（容忍首尾空白与 1 位小时/分钟，如 "7:5"）。解析失败返回 false 且不改 out，
// 内部绝不抛异常（调用方要给 Toast，不能靠异常兜）。
inline bool parse_hhmm(const std::string& text, int& minute_of_day) {
  const size_t begin = text.find_first_not_of(" \t\r\n");
  if (begin == std::string::npos) return false;
  const size_t end = text.find_last_not_of(" \t\r\n");
  const size_t colon = text.find(':', begin);
  if (colon == std::string::npos || colon >= end || colon == begin) return false;
  int hour = 0;
  for (size_t i = begin; i < colon; ++i) {
    const char c = text[i];
    if (c < '0' || c > '9') return false;
    hour = hour * 10 + (c - '0');
    if (hour > 23) return false;
  }
  int minute = 0;
  for (size_t i = colon + 1; i <= end; ++i) {
    const char c = text[i];
    if (c < '0' || c > '9') return false;
    minute = minute * 10 + (c - '0');
    if (minute > 59) return false;
  }
  minute_of_day = hour * 60 + minute;
  return true;
}

// 格式化回 "HH:MM"（配置文件、输入框回填与 DTP 控件共用）。越界输入先钳制再格式化，
// 绝不产出 "24:xx" 这类非法文本。
inline std::string format_hhmm(int minute_of_day) {
  const int m = normalize_minute_of_day(minute_of_day);
  char buf[8];
  buf[0] = static_cast<char>('0' + (m / 60) / 10);
  buf[1] = static_cast<char>('0' + (m / 60) % 10);
  buf[2] = ':';
  buf[3] = static_cast<char>('0' + (m % 60) / 10);
  buf[4] = static_cast<char>('0' + (m % 60) % 10);
  buf[5] = '\0';
  return std::string(buf);
}

}  // namespace clock_hm
