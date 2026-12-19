// 单元测试：唤醒结果判定（wake_outcome.h）。
//
// 防的症状：**「闹钟响过」被当成「机器真的醒过来了」**。
// 用户态定时器（SetWaitableTimer + fResume）只能把机器从睡眠（S3）唤醒；休眠（S4）
// 等于关机，它根本唤不醒机器 —— 但到点时内核计时器照样「响」。于是 2026-12-19 实机：
// 机器带着 10:00 的唤醒计划进入休眠，到点后一直睡到 10:04:40 才被用户手动唤醒，
// 而计划却被记成「已执行」（用户看到的就是「显示执行成功，机器却没醒」）。
//
// 这里钉死的是判定规则本身：到期时机器在不在睡、醒来时晚了多少 → 算成功还是算迟到。
// 只测纯函数：冻结检测、句柄回收、任务计划程序注册都是集成层的事（见 wake_rtc.h）。
#include <cstdio>

#include "wake_outcome.h"

namespace {

int g_fail = 0;

#define CHECK(cond, name)                       \
  do {                                          \
    if (cond) {                                 \
      std::printf("[PASS] %s\n", name);         \
    } else {                                    \
      std::printf("[FAIL] %s\n", name);         \
      ++g_fail;                                 \
    }                                          \
  } while (0)

constexpr int64_t kMinute = 60 * 1000;

void test_judge() {
  using wake_outcome::Result;

  // 到点时机器醒着（进程没被冻结）：定时器正常触发，算成功 —— 哪怕机器是「本来就没睡」。
  CHECK(wake_outcome::judge(false, 1000 * kMinute, 1000 * kMinute, wake_outcome::kDefaultGraceMs) ==
            Result::Fired,
        "到点时机器没睡 -> 算成功");

  // 到点时机器在睡，且按时醒（RTC 闹钟有分钟级误差）→ 算成功。
  CHECK(wake_outcome::judge(true, 1000 * kMinute, 1000 * kMinute, wake_outcome::kDefaultGraceMs) ==
            Result::Fired,
        "睡着到点但按时醒 -> 算成功");
  CHECK(wake_outcome::judge(true, 1000 * kMinute, 1000 * kMinute + 30 * 1000,
                             wake_outcome::kDefaultGraceMs) == Result::Fired,
        "迟到 30 秒仍在容差内 -> 算成功");
  CHECK(wake_outcome::judge(true, 1000 * kMinute, 1000 * kMinute + 2 * kMinute,
                             wake_outcome::kDefaultGraceMs) == Result::Fired,
        "迟到 2 分钟仍在容差内 -> 算成功");

  // 到点时机器在睡，醒来晚了超过容差 → **必须**报迟到（2026-12-19 实机就是这个）。
  CHECK(wake_outcome::judge(true, 1000 * kMinute, 1000 * kMinute + 4 * kMinute + 40 * 1000,
                             wake_outcome::kDefaultGraceMs) == Result::Late,
        "迟到 4 分 40 秒 -> 报未按时唤醒");
  CHECK(wake_outcome::judge(true, 1000 * kMinute, 1000 * kMinute + 60 * kMinute,
                             wake_outcome::kDefaultGraceMs) == Result::Late,
        "迟到 1 小时 -> 报未按时唤醒");

  // 容差是判据的一部分：把容差放大，迟到 4 分钟也算成功（说明判定确实看容差）。
  CHECK(wake_outcome::judge(true, 1000 * kMinute, 1000 * kMinute + 4 * kMinute,
                             10 * kMinute) == Result::Fired,
        "容差放大到 10 分钟 -> 迟到 4 分钟算成功");
}

void test_late_ms() {
  // 文案用的迟到时长：没迟到为 0，迟到取实际差值。
  CHECK(wake_outcome::late_ms(false, 1000 * kMinute, 2000 * kMinute) == 0,
        "到点时机器没睡 -> 迟到时长为 0");
  CHECK(wake_outcome::late_ms(true, 1000 * kMinute, 1000 * kMinute) == 0,
        "按时醒 -> 迟到时长为 0");
  CHECK(wake_outcome::late_ms(true, 1000 * kMinute, 1000 * kMinute + 4 * kMinute + 40 * 1000) ==
            4 * kMinute + 40 * 1000,
        "迟到时长取实际差值（4 分 40 秒）");
}

}  // namespace

int main() {
  test_judge();
  test_late_ms();
  if (g_fail == 0) {
    std::printf("\n全部唤醒结果判定测试通过\n");
    return 0;
  }
  std::printf("\n%d 项唤醒结果判定测试失败\n", g_fail);
  return 1;
}
