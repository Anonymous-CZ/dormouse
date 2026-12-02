// 单元测试：亮度换算纯数学（src/display_math.h）。
// 该头刻意不 include <windows.h>、不碰 COM / DDC 句柄，因此本测试可独立链接运行。
// 覆盖点：百分比→设备原始档位（含上限未上报、非 0 下界的退化）、原始档位→百分比、
//         WMI 离散档位吸附。这些换算错了的表现是「能调亮度但调不到位/调不到头」，
//         在没有对应硬件的机器上看不出来，只能靠断言钉死。
#include <cstdio>
#include <vector>

#include "display_math.h"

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

using display::math::percent_to_raw;
using display::math::raw_to_percent;
using display::math::snap_to_level;

// 百分比 → 设备档位。0~100 的屏必须恒等；非 0~100 的屏按比例缩放且贴合两端。
void test_percent_to_raw() {
  CHECK(percent_to_raw(0, 0, 100) == 0, "0% -> 0（0~100 屏）");
  CHECK(percent_to_raw(45, 0, 100) == 45, "45% 恒等（0~100 屏）");
  CHECK(percent_to_raw(100, 0, 100) == 100, "100% -> 上限（0~100 屏）");

  CHECK(percent_to_raw(50, 0, 255) == 128, "50% -> 128（0~255 屏，四舍五入不截断）");
  CHECK(percent_to_raw(0, 0, 255) == 0, "0% -> 0（0~255 屏）");
  CHECK(percent_to_raw(100, 0, 255) == 255, "100% -> 255（0~255 屏，能调到尽头）");

  // 非 0 下界：20~80。50% 落在中点 50。
  CHECK(percent_to_raw(50, 20, 80) == 50, "50% -> 中点（20~80 屏）");
  CHECK(percent_to_raw(0, 20, 80) == 20, "0% -> 下界（20~80 屏，不越界到 0）");
  CHECK(percent_to_raw(100, 20, 80) == 80, "100% -> 上界（20~80 屏）");

  // 越界输入钳制：界面理论上给 0~100，但外部指令（云端 payload）可能给别的值。
  CHECK(percent_to_raw(-5, 0, 100) == 0, "负百分比钳到 0");
  CHECK(percent_to_raw(300, 0, 100) == 100, "超上限百分比钳到 100");

  // 上限未上报 / 上限非法：退化为 0~100，绝不能除零或产出负值。
  CHECK(percent_to_raw(50, 0, 0) == 50, "上限为 0 退化为 0~100");
  CHECK(percent_to_raw(50, 0, -1) == 50, "上限为负退化为 0~100");
  CHECK(percent_to_raw(30, 60, 40) == 30, "min>max 退化为 0~100");
}

// 设备档位 → 百分比：与上一条互为逆运算，且必须钳在 0~100。
void test_raw_to_percent() {
  CHECK(raw_to_percent(0, 0, 100) == 0, "0 -> 0%（0~100 屏）");
  CHECK(raw_to_percent(45, 0, 100) == 45, "45 -> 45%（0~100 屏）");
  CHECK(raw_to_percent(255, 0, 255) == 100, "255 -> 100%（0~255 屏）");
  CHECK(raw_to_percent(128, 0, 255) == 50, "128 -> 50%（0~255 屏）");
  CHECK(raw_to_percent(300, 0, 255) == 100, "超上限档位钳到 100%");
  CHECK(raw_to_percent(-5, 0, 100) == 0, "负档位钳到 0%");
  CHECK(raw_to_percent(50, 20, 80) == 50, "中点档位 -> 50%（20~80 屏）");
  CHECK(raw_to_percent(20, 20, 80) == 0, "下界档位 -> 0%（20~80 屏）");
  CHECK(raw_to_percent(50, 0, 0) == 50, "上限为 0 退化为 0~100");
}

// 往返一致性：能读会写的显示器不该出现「调 50% 回读成 49%」这类跳动。
void test_round_trip() {
  for (int percent = 0; percent <= 100; ++percent) {
    const int raw = percent_to_raw(percent, 0, 255);
    if (raw_to_percent(raw, 0, 255) != percent) {
      std::printf("[FAIL] 0~255 屏往返不一致 percent=%d raw=%d\n", percent, raw);
      ++g_fail;
      return;
    }
  }
  CHECK(true, "0~255 屏 0~100% 往返一致");
}

// WMI 内屏只接受离散档位，必须吸附到最近的一档。
void test_snap_to_level() {
  const std::vector<int> levels{0, 10, 20, 30, 40, 50, 60, 70, 80, 90, 100};
  CHECK(snap_to_level(43, levels) == 40, "43 -> 40（吸附到下方最近档）");
  CHECK(snap_to_level(47, levels) == 50, "47 -> 50（吸附到上方最近档）");
  CHECK(snap_to_level(0, levels) == 0, "0 -> 0（下界）");
  CHECK(snap_to_level(100, levels) == 100, "100 -> 100（上界）");

  const std::vector<int> coarse{0, 50, 100};
  CHECK(snap_to_level(30, coarse) == 50, "稀疏档位 30 -> 50（严格小于才换档）");
  CHECK(snap_to_level(25, coarse) == 0, "稀疏档位 25 -> 0");

  const std::vector<int> empty;
  CHECK(snap_to_level(37, empty) == 37, "没有档位信息时原值返回");
}

}  // namespace

int main() {
  test_percent_to_raw();
  test_raw_to_percent();
  test_round_trip();
  test_snap_to_level();
  if (g_fail == 0) {
    std::printf("\n全部亮度换算测试通过\n");
    return 0;
  }
  std::printf("\n%d 项亮度换算测试失败\n", g_fail);
  return 1;
}
