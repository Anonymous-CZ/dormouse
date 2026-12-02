// 单元测试：滑块数值换算纯数学（gui/slider_math.h）。
// 该头刻意不 include <windows.h>，也不依赖 RectF / GDI+，因此本测试可独立链接运行。
// 覆盖点：数值夹取、比例换算、像素→数值（含越界与退化轨道）、手柄位置、轨道几何。
#include <cmath>
#include <cstdio>

#include "gui/slider_math.h"

namespace {

int g_fail = 0;

#define CHECK(cond, name)                                                     \
  do {                                                                        \
    if (cond) {                                                               \
      std::printf("[PASS] %s\n", name);                                       \
    } else {                                                                  \
      std::printf("[FAIL] %s\n", name);                                       \
      ++g_fail;                                                               \
    }                                                                         \
  } while (0)

// 浮点比较：换算里有一次除法，不能用 == 钉死（避免把舍入误差当成回归）。
#define CHECK_NEAR(actual, expected, name)                                    \
  do {                                                                        \
    const float a_ = static_cast<float>(actual);                              \
    const float e_ = static_cast<float>(expected);                            \
    if (std::fabs(a_ - e_) <= 1e-4f) {                                        \
      std::printf("[PASS] %s\n", name);                                       \
    } else {                                                                  \
      std::printf("[FAIL] %s (actual=%g expected=%g)\n", name,                 \
                  static_cast<double>(a_), static_cast<double>(e_));          \
      ++g_fail;                                                               \
    }                                                                         \
  } while (0)

using gui::slider_math::clamp_value;
using gui::slider_math::handle_center_x;
using gui::slider_math::ratio_of;
using gui::slider_math::track_geometry;
using gui::slider_math::value_from_x;

// 数值夹取：正常区间 + 越界 + 退化区间（上游把 min/max 传反或传相等）。
void test_clamp_value() {
  CHECK_NEAR(clamp_value(50.0f, 0.0f, 100.0f), 50.0f, "clamp 区间内不变");
  CHECK_NEAR(clamp_value(-10.0f, 0.0f, 100.0f), 0.0f, "clamp 低于下界取下界");
  CHECK_NEAR(clamp_value(120.0f, 0.0f, 100.0f), 100.0f, "clamp 高于上界取上界");
  CHECK_NEAR(clamp_value(-5.0f, 0.0f, 0.0f), 0.0f, "clamp min==max 退化为该值");
  CHECK_NEAR(clamp_value(50.0f, 60.0f, 40.0f), 40.0f, "clamp min>max 退化取 max");
  CHECK_NEAR(clamp_value(0.0f, 5.0f, 100.0f), 5.0f, "clamp 值为 0 但下界非 0");
}

// 数值 → 归一化比例，恒落在 [0,1]，零跨度不得出现除零。
void test_ratio_of() {
  CHECK_NEAR(ratio_of(0.0f, 0.0f, 100.0f), 0.0f, "ratio 最小值=0");
  CHECK_NEAR(ratio_of(25.0f, 0.0f, 100.0f), 0.25f, "ratio 25/100");
  CHECK_NEAR(ratio_of(100.0f, 0.0f, 100.0f), 1.0f, "ratio 最大值=1");
  CHECK_NEAR(ratio_of(-5.0f, 0.0f, 100.0f), 0.0f, "ratio 越界下钳到 0");
  CHECK_NEAR(ratio_of(200.0f, 0.0f, 100.0f), 1.0f, "ratio 越界上钳到 1");
  CHECK_NEAR(ratio_of(5.0f, 10.0f, 10.0f), 0.0f, "ratio 零跨度不除零");
  CHECK_NEAR(ratio_of(5.0f, 10.0f, 0.0f), 0.0f, "ratio max<min 不除零");
  // 非 0 起点：min=20 max=80，50 恰为中点。
  CHECK_NEAR(ratio_of(50.0f, 20.0f, 80.0f), 0.5f, "ratio 非 0 起点中点");
}

// 像素 → 数值：滑块拖拽的核心契约（按下即跳值）。
void test_value_from_x() {
  // 轨道 x=100 w=200 → 100px 处是 0，200px 处是 50，300px 处是 100。
  CHECK_NEAR(value_from_x(100.0f, 100.0f, 200.0f, 0.0f, 100.0f), 0.0f,
             "x=左端 -> min");
  CHECK_NEAR(value_from_x(200.0f, 100.0f, 200.0f, 0.0f, 100.0f), 50.0f,
             "x=中点 -> 50");
  CHECK_NEAR(value_from_x(300.0f, 100.0f, 200.0f, 0.0f, 100.0f), 100.0f,
             "x=右端 -> max");
  CHECK_NEAR(value_from_x(50.0f, 100.0f, 200.0f, 0.0f, 100.0f), 0.0f,
             "x<左端 钳到 min");
  CHECK_NEAR(value_from_x(999.0f, 100.0f, 200.0f, 0.0f, 100.0f), 100.0f,
             "x>右端 钳到 max");
  CHECK_NEAR(value_from_x(180.0f, 100.0f, 0.0f, 0.0f, 100.0f), 0.0f,
             "零宽轨道退回 min（不产生 NaN）");
  CHECK_NEAR(value_from_x(180.0f, 100.0f, -20.0f, 0.0f, 100.0f), 0.0f,
             "负宽轨道退回 min");
  // 非 0 下限：min=20 max=80。
  CHECK_NEAR(value_from_x(200.0f, 100.0f, 200.0f, 20.0f, 80.0f), 50.0f,
             "非 0 下限的中点");
  CHECK_NEAR(value_from_x(300.0f, 100.0f, 200.0f, 20.0f, 80.0f), 80.0f,
             "非 0 下限的右端 -> max");
}

// 手柄中心位置：轨道两端时手柄圆心恰在轨道端点，不溢出（配合 track_geometry 的内缩）。
void test_handle_center_x() {
  CHECK_NEAR(handle_center_x(100.0f, 200.0f, 0.0f), 100.0f, "手柄 ratio=0 在左端");
  CHECK_NEAR(handle_center_x(100.0f, 200.0f, 0.5f), 200.0f, "手柄 ratio=0.5 在中点");
  CHECK_NEAR(handle_center_x(100.0f, 200.0f, 1.0f), 300.0f, "手柄 ratio=1 在右端");
  CHECK_NEAR(handle_center_x(100.0f, 200.0f, 2.0f), 300.0f, "手柄 ratio 越界钳到 1");
  CHECK_NEAR(handle_center_x(100.0f, 200.0f, -1.0f), 100.0f, "手柄 ratio 越界钳到 0");
}

// 行命中区 → 轨迹：左右各内缩半个手柄（手柄不溢出），垂直居中。
void test_track_geometry() {
  const auto t = track_geometry(0.0f, 200.0f, 400.0f, 32.0f, 8.0f, 20.0f);
  CHECK_NEAR(t.x, 10.0f, "track x 内缩半个手柄");
  CHECK_NEAR(t.w, 380.0f, "track w 左右各减半个手柄");
  CHECK_NEAR(t.y, 212.0f, "track 垂直居中于行");
  CHECK_NEAR(t.h, 8.0f, "track 高度取 track_h");

  const auto narrow = track_geometry(0.0f, 0.0f, 12.0f, 20.0f, 8.0f, 20.0f);
  CHECK_NEAR(narrow.w, 0.0f, "行比手柄还窄 → 宽度钳到 0（无负宽）");

  const auto tall = track_geometry(0.0f, 0.0f, 100.0f, 16.0f, 40.0f, 20.0f);
  CHECK_NEAR(tall.y, -12.0f, "轨道比行还高时仍保持居中（不崩、不夹取错位）");
}

}  // namespace

int main() {
  test_clamp_value();
  test_ratio_of();
  test_value_from_x();
  test_handle_center_x();
  test_track_geometry();
  if (g_fail == 0) {
    std::printf("\n全部滑块数学测试通过\n");
    return 0;
  }
  std::printf("\n%d 项滑块数学测试失败\n", g_fail);
  return 1;
}
