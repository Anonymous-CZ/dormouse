// 单元测试：息屏倒计时判定纯逻辑（gui/monitor_off_countdown.h）。
// 覆盖点：第一拍只建基线（不自我取消）、无输入等待、有输入取消、到期触发、
//         取消优先于到期、tick 回绕、未在途时一律 Idle。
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
using gui::monitor_off_countdown::kCountdownMs;
using gui::monitor_off_countdown::Tick;

constexpr int64_t kDeadline = 100000 + kCountdownMs;

// 未在途：无论时间和 tick 怎么变都不应触发任何动作。
void test_idle() {
  CHECK(evaluate(false, kDeadline + 5000, kDeadline, true, 7, 8) == Tick::Idle,
        "未在途时不因输入而取消");
  CHECK(evaluate(false, kDeadline + 5000, kDeadline, true, 7, 7) == Tick::Idle,
        "未在途时到期也不触发");
  CHECK(evaluate(false, 0, 0, false, 0, 0) == Tick::Idle, "零值参数下仍为 Idle");
}

// 第一拍只建基线：这是「点击息屏按钮」这一次输入本身不能把自己取消掉的关键。
void test_first_tick_establishes_baseline() {
  CHECK(evaluate(true, 100100, kDeadline, false, 0, 42) == Tick::EstablishBaseline,
        "第一拍只建基线");
  // 即便此刻已经过了 deadline（例如机器卡了一下），第一拍也只建基线，
  // 下一拍才会判定到期 —— 免得跳过「反悔窗口」直接息屏。
  CHECK(evaluate(true, kDeadline + 9000, kDeadline, false, 0, 42) ==
            Tick::EstablishBaseline,
        "第一拍不判定到期");
}

// 建立基线之后：tick 不变 = 无输入 -> 等待（未到期）。
void test_wait() {
  CHECK(evaluate(true, 100500, kDeadline, true, 42, 42) == Tick::Wait, "无输入且未到期等待");
  CHECK(evaluate(true, kDeadline - 1, kDeadline, true, 42, 42) == Tick::Wait,
        "到期前一毫秒仍等待");
}

// 有新输入 -> 取消。
void test_cancel_on_input() {
  CHECK(evaluate(true, 100500, kDeadline, true, 42, 43) == Tick::Cancel, "tick 前进即取消");
  CHECK(evaluate(true, kDeadline - 1, kDeadline, true, 42, 900) == Tick::Cancel,
        "到期前一刻的输入仍然取消");
}

// 取消优先于到期：同一拍里既过了 deadline 又有新输入时不得息屏。
void test_cancel_wins_over_fire() {
  CHECK(evaluate(true, kDeadline, kDeadline, true, 42, 43) == Tick::Cancel,
        "同一拍内输入优先于到期");
  CHECK(evaluate(true, kDeadline + 1000, kDeadline, true, 42, 43) == Tick::Cancel,
        "已过期但检测到输入仍取消");
  CHECK(evaluate(true, kDeadline, kDeadline, true, 42, 42) == Tick::Fire,
        "无输入且到期才触发");
  CHECK(evaluate(true, kDeadline + 1, kDeadline, true, 42, 42) == Tick::Fire, "过期后触发");
}

// 32 位 tick 回绕（49.7 天）：数值变小也必须判成「有新输入」。
void test_tick_wraparound() {
  CHECK(evaluate(true, 100500, kDeadline, true, 0xFFFFFFF0u, 0x00000010u) == Tick::Cancel,
        "tick 回绕后仍能识别新输入");
  CHECK(evaluate(true, 100500, kDeadline, true, 0x00000010u, 0x00000010u) == Tick::Wait,
        "回绕区间内 tick 相同仍是等待");
}

// 倒计时长度是契约的一部分（前端文案按它写死）。
void test_countdown_length() {
  CHECK(kCountdownMs == 3000, "倒计时为 3 秒");
}

}  // namespace

int main() {
  test_idle();
  test_first_tick_establishes_baseline();
  test_wait();
  test_cancel_on_input();
  test_cancel_wins_over_fire();
  test_tick_wraparound();
  test_countdown_length();
  if (g_fail == 0) {
    std::printf("\n全部息屏倒计时测试通过\n");
    return 0;
  }
  std::printf("\n%d 项息屏倒计时测试失败\n", g_fail);
  return 1;
}
