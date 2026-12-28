// 单元测试：息屏倒计时判定纯逻辑（gui/monitor_off_countdown.h）。
// 覆盖点：第一次点击立即息屏、3 秒内同按钮点亮、鼠标键盘不影响状态、窗口到期、
//         到期后点击重新息屏、未在途时一律 Idle。
#include <cstdio>

#include "gui/monitor_off_countdown.h"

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

using gui::monitor_off_countdown::evaluate;
using gui::monitor_off_countdown::click;
using gui::monitor_off_countdown::ClickAction;
using gui::monitor_off_countdown::kCountdownMs;
using gui::monitor_off_countdown::Tick;

constexpr int64_t kDeadline = 100000 + kCountdownMs;

// 未在途：无论时间和 tick 怎么变都不应触发任何动作。
void test_idle() {
  CHECK(evaluate(false, kDeadline + 5000, kDeadline) == Tick::Idle, "未在途时不触发");
  CHECK(evaluate(false, 0, 0) == Tick::Idle, "零值参数下仍为 Idle");
}

void test_wait() {
  CHECK(evaluate(true, 100500, kDeadline) == Tick::Wait, "恢复窗口内等待");
  CHECK(evaluate(true, kDeadline - 1, kDeadline) == Tick::Wait, "到期前一毫秒仍等待");
}

void test_expire() {
  CHECK(evaluate(true, kDeadline, kDeadline) == Tick::Expire, "到期结束恢复窗口");
  CHECK(evaluate(true, kDeadline + 1, kDeadline) == Tick::Expire, "过期后保持结束状态");
  CHECK(evaluate(false, kDeadline + 1, kDeadline) == Tick::Idle, "无在途窗口时保持 Idle");
}

void test_click_actions() {
  CHECK(click(false, 100000, kDeadline) == ClickAction::TurnOff, "首次点击立即息屏");
  CHECK(click(true, kDeadline - 1, kDeadline) == ClickAction::TurnOn,
        "三秒内再次点击同按钮点亮");
  CHECK(click(true, kDeadline, kDeadline) == ClickAction::TurnOff,
        "窗口到期后点击开启新一轮息屏");
  CHECK(click(true, kDeadline + 1, kDeadline) == ClickAction::TurnOff,
        "窗口过期后点击开启新一轮息屏");
}

// 倒计时长度是契约的一部分（前端文案按它写死）。
void test_countdown_length() {
  CHECK(kCountdownMs == 3000, "倒计时为 3 秒");
}

}  // namespace

int main() {
  test_idle();
  test_wait();
  test_expire();
  test_click_actions();
  test_countdown_length();
  if (g_fail == 0) {
    std::printf("\n全部息屏倒计时测试通过\n");
    return 0;
  }
  std::printf("\n%d 项息屏倒计时测试失败\n", g_fail);
  return 1;
}
