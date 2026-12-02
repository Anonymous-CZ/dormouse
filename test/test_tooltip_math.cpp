// 单元测试：悬浮提示气泡落位纯数学（gui/tooltip_math.h）。
// 该头刻意不 include <windows.h>，也不依赖 RectF / GDI+，因此本测试可独立链接运行。
// 覆盖点：下方优先并水平居中、下方不足翻上、上下都放不下时贴边钳制、
//         左右越界内收、客户区小于气泡时退化到内边距（绝不返回负坐标）、gap/pad 可覆盖。
#include <cmath>
#include <cstdio>

#include "gui/tooltip_math.h"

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

// 浮点比较：落位里有多处加减，不能用 == 钉死（避免把舍入误差当成回归）。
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

using gui::tooltip_math::kGap;
using gui::tooltip_math::kPad;
using gui::tooltip_math::place;

// 窗口 960×680 是主窗口默认客户区尺寸，作为绝大多数用例的基准。
constexpr float kW = 960.0f;
constexpr float kH = 680.0f;

// 默认：锚点下方 8px、水平与锚点居中对齐。
void test_below_centered() {
  const auto p = place(100.0f, 100.0f, 54.0f, 26.0f, 120.0f, 30.0f, kW, kH);
  CHECK_NEAR(p.x, 100.0f + (54.0f - 120.0f) / 2.0f, "下方：气泡水平居中于锚点");
  CHECK_NEAR(p.y, 100.0f + 26.0f + kGap, "下方：气泡顶边 = 锚点底边 + 间距");
  CHECK_NEAR(kGap, 8.0f, "默认间距为 8");
  CHECK_NEAR(kPad, 8.0f, "默认内边距为 8");
}

// 软件控制页行内按钮紧贴卡片右缘：气泡必须往内收，右端不出界。
void test_right_edge_pulls_inward() {
  const auto p = place(900.0f, 100.0f, 54.0f, 26.0f, 200.0f, 30.0f, kW, kH);
  CHECK_NEAR(p.x, kW - kPad - 200.0f, "右缘：气泡右端收到内边距处");
  CHECK(p.x + 200.0f <= kW - kPad + 1e-4f, "右缘：气泡不出界");
  CHECK_NEAR(p.y, 134.0f, "右缘：垂直位置不受水平钳制影响");
}

// 左缘：居中会算出负 x，必须收到内边距，绝不返回负坐标。
void test_left_edge_pulls_inward() {
  const auto p = place(0.0f, 100.0f, 54.0f, 26.0f, 200.0f, 30.0f, kW, kH);
  CHECK_NEAR(p.x, kPad, "左缘：气泡收到左内边距");
  CHECK(p.x >= 0.0f, "左缘：x 非负");
}

// 底部锚点：下方放不下 → 翻到上方（上方空间足够时）。
void test_flip_above_when_bottom_tight() {
  const auto p = place(400.0f, 640.0f, 54.0f, 26.0f, 120.0f, 30.0f, kW, kH);
  CHECK_NEAR(p.y, 640.0f - kGap - 30.0f, "底部：气泡翻到锚点上方");
  CHECK(p.y + 30.0f <= 640.0f, "底部：翻上的气泡不盖住锚点");
}

// 顶部锚点不会被「翻上」逻辑推到负坐标（下方空间足够时不翻转）。
void test_top_anchor_stays_below() {
  const auto p = place(400.0f, 4.0f, 54.0f, 26.0f, 120.0f, 30.0f, kW, kH);
  CHECK_NEAR(p.y, 4.0f + 26.0f + kGap, "顶部：下方有空间时仍放在下方");
  CHECK(p.y >= 0.0f, "顶部：y 非负");
}

// 上下都放不下（客户区矮且锚点靠近顶部）：贴边钳制，不越出客户区。
void test_bottom_clamp_when_no_room_anywhere() {
  const auto p = place(100.0f, 10.0f, 54.0f, 26.0f, 120.0f, 60.0f, kW, 100.0f);
  CHECK_NEAR(p.y, 100.0f - kPad - 60.0f, "矮客户区：气泡贴到客户区底部");
  CHECK(p.y + 60.0f <= 100.0f - kPad + 1e-4f, "矮客户区：下缘不出界");
}

// 客户区比气泡还小：上限会算出负数，靠下限兜回内边距 → 恒非负。
void test_degenerate_client_never_negative() {
  const auto p = place(10.0f, 10.0f, 54.0f, 26.0f, 200.0f, 60.0f, 100.0f, 40.0f);
  CHECK_NEAR(p.x, kPad, "过小客户区：x 退化为内边距");
  CHECK_NEAR(p.y, kPad, "过小客户区：y 退化为内边距");
  CHECK(p.x >= 0.0f && p.y >= 0.0f, "过小客户区：坐标非负");
}

// 零尺寸气泡（文案测量为 0 的极端输入）不应产生 NaN 或负坐标。
void test_zero_size_tip() {
  const auto p = place(100.0f, 100.0f, 54.0f, 26.0f, 0.0f, 0.0f, kW, kH);
  CHECK_NEAR(p.x, 127.0f, "零宽气泡：落在锚点水平中心");
  CHECK_NEAR(p.y, 134.0f, "零高气泡：仍在锚点下方");
}

// gap / pad 可覆盖（供调用方按视觉需要微调，不影响默认常量）。
void test_gap_pad_override() {
  const auto p = place(100.0f, 100.0f, 54.0f, 26.0f, 120.0f, 30.0f, kW, kH, 0.0f, 0.0f);
  CHECK_NEAR(p.x, 100.0f + (54.0f - 120.0f) / 2.0f, "覆盖 pad=0 不影响水平居中");
  CHECK_NEAR(p.y, 126.0f, "覆盖 gap=0：气泡紧贴锚点下方");
}

// 锚点尺寸为 0 的退化输入（例如未来用于图标热区）不崩、不返回负值。
void test_zero_size_anchor() {
  const auto p = place(500.0f, 300.0f, 0.0f, 0.0f, 120.0f, 28.0f, kW, kH);
  CHECK_NEAR(p.x, 440.0f, "零尺寸锚点：以锚点为中心");
  CHECK_NEAR(p.y, 308.0f, "零尺寸锚点：锚点下方 + 间距");
}

}  // namespace

int main() {
  test_below_centered();
  test_right_edge_pulls_inward();
  test_left_edge_pulls_inward();
  test_flip_above_when_bottom_tight();
  test_top_anchor_stays_below();
  test_bottom_clamp_when_no_room_anywhere();
  test_degenerate_client_never_negative();
  test_zero_size_tip();
  test_gap_pad_override();
  test_zero_size_anchor();
  if (g_fail == 0) {
    std::printf("\n全部悬浮提示落位测试通过\n");
    return 0;
  }
  std::printf("\n%d 项悬浮提示落位测试失败\n", g_fail);
  return 1;
}
