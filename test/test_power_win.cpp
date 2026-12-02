// 单元测试：power 层的 Windows 语义与锁屏干跑开关（src/power.cpp）。
//
// 为什么需要真实 API 而不是纯逻辑单测：这两个函数是「定时唤醒后保持清醒」唯一的触发依据与
// 唯一的副作用出口，写错的表现都很隐蔽 ——
//   - wake_timer_signaled 写反（例如用 WAIT_TIMEOUT 判定、或忘了手动复位定时器触发后保持
//     signaled），窗口永远不启动，但单元测试与截图都看不出来；
//   - set_keep_awake 漏清请求 → 机器再也不自动睡；漏发 → 功能等于没做。
// 因此这里建一个真实的 waitable timer（1 秒后到期）验证查询语义，并验证开关的幂等性。
//
// 不覆盖：SetThreadExecutionState 是否真的被系统采纳（那需要 `powercfg /requests` 观察，
// 命令行可用 `hibernate-ctl.exe --debug-keep-awake=N` 人工验证）。
#include <cstdio>
#include <exception>

#include <windows.h>

#include "power.h"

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

// 无句柄（0）必须是「未触发」而不是崩溃：调用方在 wake_ 为空时不会调它，但边界要稳。
void test_null_handle() {
  CHECK(!power::wake_timer_signaled(0), "空句柄视为未触发");
}

// 保持清醒开关：首次为 true，重复调用幂等（不能返回 false 让调用方以为失败），清除同样为 true。
void test_keep_awake_idempotent() {
  CHECK(power::set_keep_awake(true), "下发保持清醒请求成功");
  CHECK(power::set_keep_awake(true), "重复下发幂等成功");
  CHECK(power::set_keep_awake(false), "清除保持清醒请求成功");
  CHECK(power::set_keep_awake(false), "重复清除幂等成功");
  // 收尾：确认最终不在保持清醒态（否则这条测试自身会让机器不睡）
  CHECK(power::set_keep_awake(false), "收尾清除仍成功");
}

// 锁屏干跑：--debug-no-lock 依赖它。真实锁屏无法在单测里断言（会把跑测试的人锁在外面），
// 因此只钉死「干跑时返回成功且不真的锁屏」这一条 —— 干跑正是为了让人能安全地跑全链路。
void test_lock_dry_run() {
  CHECK(!power::lock_dry_run(), "默认不是干跑");
  power::set_lock_dry_run(true);
  CHECK(power::lock_dry_run(), "干跑已开启");
  CHECK(power::lock_workstation(), "干跑时返回成功（不真的锁屏）");
  power::set_lock_dry_run(false);
  CHECK(!power::lock_dry_run(), "干跑已关闭");
}

// 真实 waitable timer：到期前 false，到期后 true（手动复位定时器触发后保持 signaled）。
void test_wake_timer_signaled() {
  const int64_t due = power::now_epoch_ms() + 1000;
  int64_t handle = 0;
  try {
    handle = power::arm_wake_timer(due);
  } catch (const std::exception& e) {
    // 无唤醒权限的机器（组策略/虚拟机）会在这里失败：跳过而不是判失败，
    // 与 GUI 侧「布防失败给出提示」的语义一致。
    std::printf("[SKIP] 无法布防 RTC 唤醒定时器：%s\n", e.what());
    return;
  }

  CHECK(!power::wake_timer_signaled(handle), "到期前未触发");
  // 到期前一直轮询到 signaled（最坏 3 秒），避免慢机器上固定 sleep 造成偶发失败。
  bool signaled = false;
  for (int i = 0; i < 60 && !signaled; ++i) {
    Sleep(50);
    signaled = power::wake_timer_signaled(handle);
  }
  CHECK(signaled, "到期后保持 triggered（手动复位定时器）");
  CHECK(power::wake_timer_signaled(handle), "再次查询仍为 triggered");

  power::release_wake_timer(handle);
}

}  // namespace

int main() {
  test_null_handle();
  test_keep_awake_idempotent();
  test_lock_dry_run();
  test_wake_timer_signaled();
  if (g_fail == 0) {
    std::printf("\n全部电源层 Windows 语义测试通过\n");
    return 0;
  }
  std::printf("\n%d 项电源层 Windows 语义测试失败\n", g_fail);
  return 1;
}
