// 亮度换算的纯数学部分（不 include <windows.h>、不碰 COM / DDC 句柄）。
//
// 为什么单独成头：DDC/CI 的低层 VCP 与 WMI 报出来的都是「原始档位 + 上限」而不是百分比
// （多数外接屏是 0~100，也有 0~255 的固件；WMI 内屏给的是一组离散 Levels）。换算写错的
// 表现是「能调但永远调不到位 / 调不到头」，在没有对应硬件的机器上完全看不出来，
// 只能靠 test_display_math 断言钉死。
#pragma once

#include <algorithm>
#include <cstdlib>
#include <vector>

namespace display {
namespace math {

// 设备上报的档位区间。max <= min（含部分固件用 0 表示「未上报上限」）时整体退化成
// 0~100 —— 宁可假设常见的 0~100，也不要拿一个坏区间去缩放，那会把亮度算到屏幕外。
struct Range {
  int min = 0;
  int max = 100;
};

inline Range normalize_range(int min_value, int max_value) {
  Range r;
  r.min = std::max(0, min_value);
  r.max = max_value;
  if (r.max <= r.min) {
    r.min = 0;
    r.max = 100;
  }
  return r;
}

// 界面百分比（0~100）→ 设备原始档位。
// 四舍五入而非截断：截断会让 50% 在 0~255 的屏上落成 127（期望 128）。
inline int percent_to_raw(int percent, int min_value, int max_value) {
  const Range r = normalize_range(min_value, max_value);
  const int p = std::clamp(percent, 0, 100);
  return r.min + (p * (r.max - r.min) + 50) / 100;
}

// 设备原始档位 → 界面百分比（0~100）。用于把读回来的真值换算成滑块位置。
inline int raw_to_percent(int raw, int min_value, int max_value) {
  const Range r = normalize_range(min_value, max_value);
  const int clamped = std::clamp(raw, r.min, r.max);
  return ((clamped - r.min) * 100 + (r.max - r.min) / 2) / (r.max - r.min);
}

// 把目标百分比吸附到设备支持的离散档位里最近的一档（WMI 的 Levels 数组）。
// levels 为空表示设备没上报档位，原样返回 target。
inline int snap_to_level(int target, const std::vector<int>& levels) {
  if (levels.empty()) return target;
  int best = levels.front();
  for (const int level : levels) {
    if (std::abs(level - target) < std::abs(best - target)) best = level;
  }
  return best;
}

}  // namespace math
}  // namespace display
