// 单元测试：「选择时刻」面板的纯逻辑（gui/time_picker_math.h）。
// 覆盖点：格编号 ↔ 时/分语义（越界一律拒绝而不是回绕）、分钟 ±1 的 0..59 环绕、
//         网格行列数与格子矩形（首格落在原点、同行同 y、下一行跨一个行高，且不与相邻格重叠）。
// 这些错了的表现是「点 07:00 设成 07:05」「点格子边缘没反应」——只在特定格子上出现，
// 靠肉眼点一遍面板几乎不可能发现，只能靠断言钉死。
#include <cstdio>

#include "gui/time_picker_math.h"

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

using namespace gui::time_picker_math;

// 编号分区的边界：前 24 格是时、接着 12 格是分、最后两个是精调按钮。
void test_partition() {
  CHECK(kCellCount == 36, "格子数 = 24 时 + 12 分");
  CHECK(kCmdCount == 38, "命令数 = 格子数 + 2（−1 分 / +1 分）");
  CHECK(is_hour_cell(0) && is_hour_cell(23), "0..23 是小时格");
  CHECK(!is_hour_cell(24), "第 24 格不再是小时格");
  CHECK(is_minute_cell(24) && is_minute_cell(35), "24..35 是分钟格");
  CHECK(!is_minute_cell(36), "第 36 格不是分钟格");
  CHECK(kMinuteDown == 36 && kMinuteUp == 37, "最后两格是 −1 / +1 分");
  CHECK(is_valid_cmd(0) && is_valid_cmd(37), "0..37 都是合法命令");
  CHECK(!is_valid_cmd(38) && !is_valid_cmd(-1), "越界一律不合法");
}

// 格编号 → 时 / 分：每一格都要落回它自己，且越界返回 -1（不静默回绕成 0）。
void test_hour_minute_of_cell() {
  CHECK(hour_of_cell(0) == 0, "0 → 00 时");
  CHECK(hour_of_cell(7) == 7, "7 → 07 时");
  CHECK(hour_of_cell(23) == 23, "23 → 23 时");
  CHECK(hour_of_cell(24) == -1, "分钟格不当时用");
  CHECK(hour_of_cell(37) == -1, "精调按钮不当时用");
  CHECK(minute_of_cell(24) == 0, "首格分钟 = 00");
  CHECK(minute_of_cell(25) == 5, "第二格分钟 = 05");
  CHECK(minute_of_cell(35) == 55, "末格分钟 = 55");
  CHECK(minute_of_cell(23) == -1, "小时格不当分钟用");
  // 12 格 × 5 分钟刚好铺满一小时：漏一格或步长写错都会在这里露出来。
  CHECK(minute_of_cell(kCellCount - 1) == 60 - kMinuteStep, "最后一格 = 55（5 分钟一档铺满）");
}

// 分钟 ±1 环绕：只在本小时里圈，不跨小时。
void test_step_minute() {
  CHECK(step_minute(0, -1) == 59, "00 − 1 分 → 59（回绕到本小时末）");
  CHECK(step_minute(59, 1) == 0, "59 + 1 分 → 00（回绕到本小时首）");
  CHECK(step_minute(30, 1) == 31, "普通 +1");
  CHECK(step_minute(30, -1) == 29, "普通 −1");
  CHECK(step_minute(0, 0) == 0, "±0 不变");
  // 大跨度（连点）也要收在 0..59，不能溢出成负数或 >59。
  CHECK(step_minute(0, -61) == 59, "跨多圈仍然收在 0..59");
  CHECK(step_minute(59, 61) == 0, "反向跨多圈同理");
}

// 点一下就改一个字段：小时格不动分钟、分钟格不动小时、精调只动分钟、非法编号不变。
void test_apply_cmd() {
  const Selection base{8, 30};
  const auto pick_hour = apply_cmd(base, 7);
  CHECK(pick_hour.hour == 7 && pick_hour.minute == 30, "点小时格只改小时，分钟保持不动");
  const auto pick_minute = apply_cmd(base, kHourCells + 2);  // 第 2 个分格 = 10 分
  CHECK(pick_minute.hour == 8 && pick_minute.minute == 10, "点分钟格只改分钟");
  const auto down = apply_cmd(base, kMinuteDown);
  CHECK(down.hour == 8 && down.minute == 29, "−1 分只动分钟");
  const auto up = apply_cmd({8, 59}, kMinuteUp);
  CHECK(up.hour == 8 && up.minute == 0, "+1 分在 59 处环绕，且不跨小时");
  const auto bad = apply_cmd(base, kCmdCount);
  CHECK(bad.hour == 8 && bad.minute == 30, "非法编号不改任何值");
}

// 网格：行列数由格子数与每行列数推出（向上取整，最后一行的空位不占行）。
void test_rows() {
  CHECK(rows_needed(kHourCells, kHourColumns) == 3, "24 格 / 8 列 = 3 行");
  CHECK(rows_needed(kMinuteCells, kMinuteColumns) == 2, "12 格 / 6 列 = 2 行");
  CHECK(rows_needed(1, 8) == 1, "不满一行也算一行");
  CHECK(rows_needed(8, 8) == 1, "刚好一行不额外占行");
  CHECK(rows_needed(9, 8) == 2, "多一格就多一行");
  CHECK(rows_needed(0, 8) == 0, "没有格子就没有行");
  CHECK(rows_needed(4, 0) == 0, "列数非法返回 0（不除零）");
}

// 格子矩形：与绘制/命中同源，这里的每一条都对应一种「点偏了」的现场症状。
void test_cell_rect() {
  const float cw = 40.0f, ch = 26.0f, gx = 6.0f, gy = 6.0f;
  const auto first = cell_rect(0, 8, 100.0f, 200.0f, cw, ch, gx, gy);
  CHECK(first.x == 100.0f && first.y == 200.0f, "首格落在原点");
  CHECK(first.w == cw && first.h == ch, "格子尺寸原样传出");

  const auto second = cell_rect(1, 8, 100.0f, 200.0f, cw, ch, gx, gy);
  CHECK(second.y == 200.0f, "同一行的 y 相同");
  CHECK(second.x == 100.0f + cw + gx, "同一行按「格宽 + 间距」推进，且不重叠");
  CHECK(second.x >= first.x + first.w, "相邻两格不重叠");

  const auto next_row = cell_rect(8, 8, 100.0f, 200.0f, cw, ch, gx, gy);
  CHECK(next_row.x == 100.0f, "换行回到最左列");
  CHECK(next_row.y == 200.0f + ch + gy, "换行按「格高 + 行距」下移");

  const auto bad = cell_rect(-1, 8, 100.0f, 200.0f, cw, ch, gx, gy);
  CHECK(bad.w == 0.0f && bad.h == 0.0f, "非法下标返回空矩形（不注册命中）");
}

}  // namespace

int main() {
  test_partition();
  test_hour_minute_of_cell();
  test_step_minute();
  test_apply_cmd();
  test_rows();
  test_cell_rect();
  if (g_fail == 0) {
    std::printf("\n全部选择时刻面板测试通过\n");
    return 0;
  }
  std::printf("\n%d 项选择时刻面板测试失败\n", g_fail);
  return 1;
}
