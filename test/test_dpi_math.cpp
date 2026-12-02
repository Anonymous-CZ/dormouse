// 单元测试：DPI 缩放纯数学（gui/dpi_math.h）。
// 该头刻意不 include <windows.h>，因此本测试可独立链接、不必拉 GUI 依赖。
// 编译：cmake ... 后运行 build/test_dpi_math
#include <cstdio>

#include "gui/dpi_math.h"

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

// scale_from_dpi：基准表 + 边界。
void test_scale_from_dpi() {
  using gui::dpi_math::scale_from_dpi;
  CHECK(scale_from_dpi(96) == 1.0f, "scale 96->1.0");
  CHECK(scale_from_dpi(120) == 1.25f, "scale 120->1.25");
  CHECK(scale_from_dpi(144) == 1.5f, "scale 144->1.5");
  CHECK(scale_from_dpi(192) == 2.0f, "scale 192->2.0");
  CHECK(scale_from_dpi(240) == 2.5f, "scale 240->2.5");
  // 0 DPI 必须退化到 1.0，挡住除以零。
  CHECK(scale_from_dpi(0) == 1.0f, "scale 0->1.0 (no div-by-zero)");
}

// to_physical：四舍五入而非截断。1.5 / 2.5 倍下截断会让右下边缘残留 1px 缝隙。
void test_to_physical() {
  using gui::dpi_math::to_physical;
  // 1.0 倍是恒等映射。
  CHECK(to_physical(100.0f, 1.0f) == 100, "to_physical 1.0x identity");
  // 200%：精确整数倍。
  CHECK(to_physical(24.0f, 2.0f) == 48, "to_physical 24@2.0x=48");
  CHECK(to_physical(100.0f, 2.0f) == 200, "to_physical 100@2.0x=200");
  // 150%：四舍五入，1*1.5=1.5 -> 2，10*1.5=15。
  CHECK(to_physical(1.0f, 1.5f) == 2, "to_physical 1@1.5x rounds to 2");
  CHECK(to_physical(10.0f, 1.5f) == 15, "to_physical 10@1.5x=15");
  CHECK(to_physical(100.0f, 1.5f) == 150, "to_physical 100@1.5x=150");
  // 250%：100*2.5=250，1*2.5=2.5 -> 3。
  CHECK(to_physical(100.0f, 2.5f) == 250, "to_physical 100@2.5x=250");
  CHECK(to_physical(1.0f, 2.5f) == 3, "to_physical 1@2.5x rounds to 3");
  // 125%：24*1.25=30。
  CHECK(to_physical(24.0f, 1.25f) == 30, "to_physical 24@1.25x=30");
}

// to_logical：to_physical 的精确逆（物理/缩放）。
void test_to_logical() {
  using gui::dpi_math::to_logical;
  CHECK(to_logical(48, 2.0f) == 24.0f, "to_logical 48@2.0x=24");
  CHECK(to_logical(150, 1.5f) == 100.0f, "to_logical 150@1.5x=100");
  // 缩放到 0 必须退化（不能除以零 -> NaN/Inf 污染命中测试）。
  CHECK(to_logical(96, 0.0f) == 96.0f, "to_logical scale=0 -> identity");
}

// clamp_dpi：挡住 GetDpiForWindow / GetDpiForSystem 的异常返回值。
void test_clamp_dpi() {
  using gui::dpi_math::clamp_dpi;
  CHECK(clamp_dpi(0) == 48, "clamp 0->48");
  CHECK(clamp_dpi(47) == 48, "clamp 47->48");
  CHECK(clamp_dpi(48) == 48, "clamp 48 stays");
  CHECK(clamp_dpi(96) == 96, "clamp 96 stays");
  CHECK(clamp_dpi(192) == 192, "clamp 192 stays");
  CHECK(clamp_dpi(481) == 480, "clamp 481->480");
  CHECK(clamp_dpi(600) == 480, "clamp 600->480");
}

}  // namespace

int main() {
  test_scale_from_dpi();
  test_to_physical();
  test_to_logical();
  test_clamp_dpi();
  if (g_fail == 0) {
    std::printf("\n全部 DPI 数学测试通过\n");
    return 0;
  }
  std::printf("\n%d 项 DPI 数学测试失败\n", g_fail);
  return 1;
}
