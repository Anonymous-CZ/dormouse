// 单元测试：休眠 / 睡眠 10 秒倒计时判定纯逻辑（gui/power_countdown.h）。
// 覆盖点：未在途一律 Idle、到期前等待、now >= deadline 才算 Fire、剩余秒数向上取整
//         （刚点开必须显示 10 而不是 9）、过期与未在途都钳成 0、动作名 → 中文标签。
#include <cstdio>
#include <string>

#include "gui/power_countdown.h"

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

using gui::power_countdown::action_label;
using gui::power_countdown::evaluate;
using gui::power_countdown::kCountdownMs;
using gui::power_countdown::remaining_seconds;
using gui::power_countdown::Tick;

constexpr int64_t kDeadline = 500000 + kCountdownMs;

// 未在途：无论时间怎么推进都不应有任何判定结果 —— 对话框已关闭时绝不能再执行电源动作。
void test_idle() {
  CHECK(evaluate(false, 0, 0) == Tick::Idle, "未在途且零值参数仍为 Idle");
  CHECK(evaluate(false, kDeadline - 5000, kDeadline) == Tick::Idle, "未在途未到期为 Idle");
  CHECK(evaluate(false, kDeadline + 60000, kDeadline) == Tick::Idle, "未在途过期也不触发");
  CHECK(remaining_seconds(false, kDeadline - 5000, kDeadline) == 0, "未在途剩余秒数为 0");
}

// 到期前一律等待：多等的一毫秒也不能提前断电。
void test_wait() {
  CHECK(evaluate(true, kDeadline - kCountdownMs, kDeadline) == Tick::Wait, "刚起计时等待");
  CHECK(evaluate(true, kDeadline - 1, kDeadline) == Tick::Wait, "到期前一毫秒仍等待");
}

// 到期（含过期）才触发：机器睡眠 / 卡顿导致心跳迟到时也必须补执行，不能静默丢弃。
void test_fire() {
  CHECK(evaluate(true, kDeadline, kDeadline) == Tick::Fire, "到点即触发");
  CHECK(evaluate(true, kDeadline + 1, kDeadline) == Tick::Fire, "超过一毫秒触发");
  CHECK(evaluate(true, kDeadline + 60000, kDeadline) == Tick::Fire, "长时间过期仍触发");
}

// 剩余秒数向上取整：起倒计时那一刻必须显示「10」，否则用户会以为少了一拍。
void test_remaining_seconds() {
  CHECK(remaining_seconds(true, kDeadline - kCountdownMs, kDeadline) == 10, "刚起显示 10 秒");
  CHECK(remaining_seconds(true, kDeadline - 9999, kDeadline) == 10, "向上取整不为 9");
  CHECK(remaining_seconds(true, kDeadline - 1000, kDeadline) == 1, "剩一秒");
  CHECK(remaining_seconds(true, kDeadline - 1, kDeadline) == 1, "剩一毫秒也算一秒");
  CHECK(remaining_seconds(true, kDeadline, kDeadline) == 0, "到点显示 0");
  CHECK(remaining_seconds(true, kDeadline + 1, kDeadline) == 0, "过期钳成 0");
}

// 动作名 → 中文标签：对话框标题与 Toast 共用这一份映射，避免多处三元式漂移。
void test_action_label() {
  CHECK(std::string(action_label("sleep")) == "睡眠", "sleep -> 睡眠");
  CHECK(std::string(action_label("hibernate")) == "休眠", "hibernate -> 休眠");
  CHECK(std::string(action_label("")) == "休眠", "空动作回退休眠");
  CHECK(std::string(action_label("shutdown")) == "休眠", "未知动作回退休眠");
}

// 倒计时长度是契约的一部分（对话框文案与远程回执的 countdownSec 都按它写）。
void test_countdown_length() {
  CHECK(kCountdownMs == 10000, "倒计时为 10 秒");
}

}  // namespace

int main() {
  test_idle();
  test_wait();
  test_fire();
  test_remaining_seconds();
  test_action_label();
  test_countdown_length();
  if (g_fail == 0) {
    std::printf("\n全部电源动作倒计时测试通过\n");
    return 0;
  }
  std::printf("\n%d 项电源动作倒计时测试失败\n", g_fail);
  return 1;
}
