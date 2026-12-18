// 主页快捷预设（3.37.0）：快捷唤醒 / 快捷休眠 / 唤醒后保持清醒三组按钮的唯一真源。
//
// 标签与数值只写这一份：page_home.cpp 画按钮用它，commands.cpp 收到命令换算分钟也用它。
// 各写一份（比如按钮写「2h」但命令按 120 分钟算成 90）看起来毫无差别，点下去才知道错。
#pragma once

namespace gui::home_presets {

inline constexpr int kPresetCount = 6;

// 快捷唤醒：前三个是「从现在起 N 小时」，后三个是「下一个 HH:00 的整点」。
// hours == 0 时用 at_hour；at_hour == 0 时用 hours —— 两组互补，不会同时为零。
inline constexpr const char* kWakeLabels[kPresetCount] = {"8h", "12h", "16h",
                                                           "明早8点", "明早9点", "明早10点"};
inline constexpr int kWakeHours[kPresetCount] = {8, 12, 16, 0, 0, 0};
inline constexpr int kWakeAtHour[kPresetCount] = {0, 0, 0, 8, 9, 10};

// 快捷休眠 与 唤醒后保持清醒 共用同一组分钟档位（用户要求两边都是 5min..3h）。
inline constexpr const char* kMinuteLabels[kPresetCount] = {"5min", "15min", "30min",
                                                             "1h", "2h", "3h"};
inline constexpr int kMinutes[kPresetCount] = {5, 15, 30, 60, 120, 180};

}  // namespace gui::home_presets
