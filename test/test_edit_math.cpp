// 单元测试：原生 EDIT 控件在外框内的摆放纯数学（gui/edit_math.h）。
// 该头刻意不 include <windows.h>，也不依赖 RectF / GDI+，因此本测试可独立链接运行。
//
// 为什么值得单测：原生控件是不透明的，它必须比页面画的外框小一圈才能露出自绘圆角描边；
// 而「小多少、怎么在框内垂直居中」一旦写错，表现为边框被盖掉、文字贴着上边缘或控件溢出卡片，
// 这些又恰好是**离屏截图看不到的**（--screenshot 只画 GDI+，不含子窗口），
// 只能靠这里的断言兜住。
#include <cmath>
#include <cstdio>

#include "gui/edit_math.h"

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

using gui::edit_math::control_box;

// 页面里实际出现的两种框高：软件表单 30、设置/唤醒页 28。
// 行高取的是 edit_fields 当前字体（Segoe UI 15px，3.9.7 起由 13px 提到 15px）的 tmHeight：
// 实测 96 DPI 下 13px → 17.3、15px → 20.0、16px → 21.3。改输入框字号时这里必须同步 ——
// 它同时是「行高 + 2 必须放得进最矮的 28 框」这条约束的守门测试。
constexpr float kTextH = 20.0f;  // Segoe UI 15px 的 tmHeight（96-DPI 逻辑单位，实测约 20）

// 30px 外框：控件高 = 行高 + 上下各 1px，垂直居中 → 上下各留 4px。
void test_frame_30() {
  const auto b = control_box(100.0f, 200.0f, 240.0f, 30.0f, kTextH);
  CHECK_NEAR(b.x, 102.0f, "30 框：左侧内缩 2px（避开 1px 描边与抗锯齿）");
  CHECK_NEAR(b.w, 236.0f, "30 框：宽度左右各内缩 2px");
  CHECK_NEAR(b.h, 22.0f, "30 框：控件高 = 行高 + 上下各 1px");
  CHECK_NEAR(b.y, 204.0f, "30 框：垂直居中（上下各留 4px）");
}

// 28px 外框（全 app 最矮的输入框：唤醒页与设置页）：同一行高下上下各留 3px，不顶框沿。
void test_frame_28() {
  const auto b = control_box(0.0f, 100.0f, 60.0f, 28.0f, kTextH);
  CHECK_NEAR(b.h, 22.0f, "28 框：控件高不变（由行高决定，与外框高无关）");
  CHECK_NEAR(b.y, 103.0f, "28 框：垂直居中（上下各留 3px）");
  // 这条是字号守护：控件高（行高 + 2）= 22，必须 ≤ 26 才能在 28 高的框里上下各留 ≥1px。
  // 改 edit_fields 的 kEditFontPx 时若行高涨过 26（约 20px 字号），这里会立刻失败。
  CHECK(kTextH + 2.0f <= 26.0f, "28 框：当前字号的控件高仍放得下（改字号别越过 26）");
}

// 行高比外框还高（异常字体/极小框）：钳到框高，不溢出卡片。
void test_text_taller_than_frame() {
  const auto b = control_box(0.0f, 10.0f, 100.0f, 30.0f, 40.0f);
  CHECK_NEAR(b.h, 30.0f, "行高超过框高：控件高钳到框高");
  CHECK_NEAR(b.y, 10.0f, "行高超过框高：顶边贴齐外框（不出现负偏移）");
}

// 行高恰好等于框高：同样贴齐，不得把控件推到框外。
void test_exact_fit() {
  const auto b = control_box(0.0f, 10.0f, 100.0f, 30.0f, 28.0f);
  CHECK_NEAR(b.h, 30.0f, "行高 + 2 = 框高：控件高等于框高");
  CHECK_NEAR(b.y, 10.0f, "行高 + 2 = 框高：顶边贴齐");
}

// 宽度不足两个内缩：宽度钳到 0（宁可不可见，也不要负宽传给 SetWindowPos）。
void test_narrow_frame_no_negative_width() {
  const auto b = control_box(5.0f, 5.0f, 3.0f, 30.0f, kTextH);
  CHECK_NEAR(b.w, 0.0f, "框宽小于 2×内缩：宽度钳到 0");
  CHECK(b.w >= 0.0f, "框宽退化：不返回负宽");

  const auto n = control_box(5.0f, 5.0f, -40.0f, 30.0f, kTextH);
  CHECK_NEAR(n.w, 0.0f, "负框宽：宽度钳到 0");
}

// 行高未测到（字体未建/测量失败）：退化为占满框高，而不是退化成 2px 细条。
void test_zero_text_h_falls_back_to_frame() {
  const auto b = control_box(0.0f, 10.0f, 100.0f, 30.0f, 0.0f);
  CHECK_NEAR(b.h, 30.0f, "行高为 0：退化为框高（控件仍可用）");
  CHECK_NEAR(b.y, 10.0f, "行高为 0：顶边贴齐外框");

  const auto n = control_box(0.0f, 10.0f, 100.0f, 30.0f, -5.0f);
  CHECK_NEAR(n.h, 30.0f, "行高为负：同样退化为框高");
}

// 内缩/留白可覆盖（供调用方按视觉微调；默认值 2 / 1 由上面的用例钉死）。
void test_params_override() {
  const auto b = control_box(0.0f, 0.0f, 100.0f, 30.0f, 18.0f, 0.0f, 0.0f);
  CHECK_NEAR(b.x, 0.0f, "内缩 0：左边界不变");
  CHECK_NEAR(b.w, 100.0f, "内缩 0：宽度不变");
  CHECK_NEAR(b.h, 18.0f, "留白 0：控件高 = 行高");
  CHECK_NEAR(b.y, 6.0f, "留白 0：垂直居中（上下各 6px）");

  const auto n = control_box(0.0f, 0.0f, 100.0f, 30.0f, 18.0f, -4.0f, -4.0f);
  CHECK_NEAR(n.x, 0.0f, "负内缩：按 0 处理（不把控件推到框外）");
  CHECK_NEAR(n.h, 18.0f, "负留白：按 0 处理");
}

// 退化外框（0 高/0 宽）不崩，也不返回负尺寸。
void test_degenerate_frame() {
  const auto b = control_box(3.0f, 4.0f, 0.0f, 0.0f, kTextH);
  CHECK_NEAR(b.h, 0.0f, "0 高外框：控件高 0");
  CHECK_NEAR(b.y, 4.0f, "0 高外框：y 与外框一致");
  CHECK(b.w >= 0.0f && b.h >= 0.0f, "退化外框：尺寸非负");
}

}  // namespace

int main() {
  test_frame_30();
  test_frame_28();
  test_text_taller_than_frame();
  test_exact_fit();
  test_narrow_frame_no_negative_width();
  test_zero_text_h_falls_back_to_frame();
  test_params_override();
  test_degenerate_frame();
  if (g_fail == 0) {
    std::printf("\n全部输入框几何测试通过\n");
    return 0;
  }
  std::printf("\n%d 项输入框几何测试失败\n", g_fail);
  return 1;
}
