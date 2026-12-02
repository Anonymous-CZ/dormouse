// 单元测试：高温守卫纯逻辑（src/gui/thermal_guard_math.h）。
//
// 这份状态机错了的后果是「不该睡的时候睡了」或「该睡的时候没睡」，而两者在界面上都只
// 表现为「没反应」或「屏幕突然黑了」—— 只能靠断言钉住。六条契约各对应一组用例：
//   ① 开关关闭 / 不在保持清醒窗口内 → 永不触发；
//   ② 越线要持续确认（一拍尖峰不算）；
//   ③ 倒计时到期才触发，且只触发一次；
//   ④ 取消之后必须重新确认（点取消不能等于没点）；
//   ⑤ 触发后有冷却（避免「醒来 30 秒又睡」的死循环）；
//   ⑥ 剩余秒数向上取整（刚起点要显示 30 而不是 29）。
#include <cstdio>
#include <string>

#include "gui/thermal_guard_math.h"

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

using namespace gui::thermal_guard_math;
using gui::thermal_guard_math::Event;
using gui::thermal_guard_math::Phase;

constexpr int64_t kT0 = 1000000;
constexpr int kNotifySec = 30;
// 确认时长与倒计时时长（毫秒），写在这里是为了让用例读起来是「秒」。
constexpr int64_t kConfirmMs = kConfirmSec * 1000;
constexpr int64_t kCountdownMs = kNotifySec * 1000;
constexpr int64_t kCooldownMs = kCooldownSec * 1000;

Inputs make_inputs(int64_t now_ms, int mask) {
  Inputs in;
  in.enabled = true;
  in.in_keep_awake_window = true;
  in.exceeded_mask = mask;
  in.notify_sec = kNotifySec;
  in.now_ms = now_ms;
  return in;
}

// ───────────────────────── ① 门控 ─────────────────────────

void test_gating_blocks_everything() {
  // 开关关闭：读数爆表也不许触发。
  State off;
  Inputs in = make_inputs(kT0, metrics_math::kGuardCpuTemp | metrics_math::kGuardGpuTemp);
  in.enabled = false;
  CHECK(update(off, in) == Event::None, "开关关闭时不触发");
  CHECK(update(off, make_inputs(kT0 + kConfirmMs * 10, in.exceeded_mask)) == Event::None,
        "关闭状态下持续越线仍不触发");
  CHECK(off.phase == Phase::Idle, "关闭状态下保持 Idle");

  // 不在保持清醒窗口内（需求：「仅在软件唤醒成功后的保持系统唤醒的时间段内启用」）。
  State outside;
  Inputs in2 = make_inputs(kT0, metrics_math::kGuardGpuTemp);
  in2.in_keep_awake_window = false;
  CHECK(update(outside, in2) == Event::None, "不在保持清醒窗口内不触发");
  CHECK(update(outside, make_inputs(kT0 + kConfirmMs * 10, in2.exceeded_mask)) == Event::None,
        "窗口外持续越线仍不触发");
}

void test_disarm_mid_countdown() {
  State s;
  update(s, make_inputs(kT0, metrics_math::kGuardGpuTemp));
  CHECK(update(s, make_inputs(kT0 + kConfirmMs, metrics_math::kGuardGpuTemp)) ==
            Event::CountdownStarted,
        "先进入倒计时（为撤销用例做准备）");

  // 中途离开保持清醒窗口 → 必须撤销在途倒计时，而不是继续走完。
  Inputs out = make_inputs(kT0 + kConfirmMs + 1000, metrics_math::kGuardGpuTemp);
  out.in_keep_awake_window = false;
  CHECK(update(s, out) == Event::Disarmed, "离开窗口时撤销倒计时");
  CHECK(s.phase == Phase::Idle, "撤销后回到 Idle");
  CHECK(remaining_seconds(s, out.now_ms) == 0, "撤销后剩余秒数归零");
}

// ───────────────────────── ② 越线确认 ─────────────────────────

void test_confirm_required() {
  State s;
  CHECK(update(s, make_inputs(kT0, metrics_math::kGuardGpuTemp)) == Event::None, "首次越线先进入确认期");
  CHECK(update(s, make_inputs(kT0 + kConfirmMs - 1, metrics_math::kGuardGpuTemp)) == Event::None,
        "确认期差 1ms 不进入倒计时");
  CHECK(update(s, make_inputs(kT0 + kConfirmMs, metrics_math::kGuardGpuTemp)) ==
            Event::CountdownStarted,
        "确认期满进入倒计时");
  CHECK(s.phase == Phase::Countdown, "进入倒计时相位");
  CHECK(s.deadline_ms == kT0 + kConfirmMs + kCountdownMs, "到期时刻 = 确认满 + 提醒时长");
  CHECK(s.exceeded_mask == metrics_math::kGuardGpuTemp, "锁定当次越线项");

  // 一拍尖峰不算数：越线一拍随即回落，确认计时必须清零。
  State spike;
  update(spike, make_inputs(kT0, metrics_math::kGuardGpuTemp));
  update(spike, make_inputs(kT0 + 1000, 0));  // 回落
  CHECK(update(spike, make_inputs(kT0 + 2000, metrics_math::kGuardGpuTemp)) == Event::None,
        "尖峰后重新计时");
  CHECK(update(spike, make_inputs(kT0 + 2000 + kConfirmMs - 1, metrics_math::kGuardGpuTemp)) ==
            Event::None,
        "重新计时且差 1ms 仍不触发");
}

// ───────────────────────── ③ 到期触发 ─────────────────────────

void test_fire_once() {
  State s;
  update(s, make_inputs(kT0, metrics_math::kGuardFan));
  const int64_t started = kT0 + kConfirmMs;
  CHECK(update(s, make_inputs(started, metrics_math::kGuardFan)) == Event::CountdownStarted, "进入倒计时");
  const int64_t deadline = s.deadline_ms;

  CHECK(update(s, make_inputs(deadline - 1, metrics_math::kGuardFan)) == Event::None,
        "到期前 1ms 不触发");
  CHECK(update(s, make_inputs(deadline, metrics_math::kGuardFan)) == Event::Fired, "到期触发");
  CHECK(s.phase == Phase::Cooldown, "触发后进入冷却");
  CHECK(s.exceeded_mask == metrics_math::kGuardFan, "触发后仍保留越线项（文案要用）");
  CHECK(update(s, make_inputs(deadline + 1, metrics_math::kGuardFan)) == Event::None,
        "已触发不会重复触发");
  CHECK(update(s, make_inputs(deadline + 2 * kConfirmMs, metrics_math::kGuardFan)) == Event::None,
        "冷却期内持续越线也不触发");
}

// ───────────────────────── ⑤ 冷却 ─────────────────────────

void test_cooldown_then_rearm() {
  State s;
  update(s, make_inputs(kT0, metrics_math::kGuardGpuTemp));
  update(s, make_inputs(kT0 + kConfirmMs, metrics_math::kGuardGpuTemp));
  const int64_t deadline = s.deadline_ms;
  CHECK(update(s, make_inputs(deadline, metrics_math::kGuardGpuTemp)) == Event::Fired, "先触发一次");

  const int64_t cooldown_end = s.cooldown_until_ms;
  CHECK(cooldown_end == deadline + kCooldownMs, "冷却时长为 kCooldownSec");
  CHECK(update(s, make_inputs(cooldown_end - 1, metrics_math::kGuardGpuTemp)) == Event::None,
        "冷却期内不布防");
  CHECK(update(s, make_inputs(cooldown_end, metrics_math::kGuardGpuTemp)) == Event::None,
        "冷却结束那一拍只回到 Idle");
  CHECK(s.phase == Phase::Idle, "冷却结束后回到 Idle");
  // 冷却结束后若仍越线：必须重新走一遍确认，不能立刻跳进倒计时。
  CHECK(update(s, make_inputs(cooldown_end + 1, metrics_math::kGuardGpuTemp)) == Event::None,
        "冷却结束后需重新确认");
  CHECK(update(s, make_inputs(cooldown_end + 1 + kConfirmMs, metrics_math::kGuardGpuTemp)) ==
            Event::CountdownStarted,
        "重新确认后可以再次进入倒计时");
}

// ───────────────────────── ④ 取消 ─────────────────────────

void test_cancel_requires_reconfirm() {
  State s;
  update(s, make_inputs(kT0, metrics_math::kGuardCpuTemp));
  CHECK(update(s, make_inputs(kT0 + kConfirmMs, metrics_math::kGuardCpuTemp)) ==
            Event::CountdownStarted,
        "先进入倒计时");

  cancel(s);
  CHECK(s.phase == Phase::Idle, "取消后回到 Idle");
  CHECK(s.exceeded_mask == 0, "取消后清掉越线项");
  CHECK(remaining_seconds(s, kT0) == 0, "取消后剩余秒数归零");

  // 关键：取消之后**不能**立刻又起一次倒计时（否则用户点取消等于没点）。
  const int64_t after = kT0 + kConfirmMs + 1000;
  CHECK(update(s, make_inputs(after, metrics_math::kGuardCpuTemp)) == Event::None,
        "取消后同一拍不会立刻重启倒计时");
  CHECK(update(s, make_inputs(after + kConfirmMs - 1, metrics_math::kGuardCpuTemp)) == Event::None,
        "取消后仍需完整确认期");
  CHECK(update(s, make_inputs(after + kConfirmMs, metrics_math::kGuardCpuTemp)) ==
            Event::CountdownStarted,
        "取消后重新确认满才再次进入倒计时");
}

// ───────────────────────── ⑥ 剩余时间口径 ─────────────────────────

void test_remaining_seconds_and_percent() {
  State s;
  update(s, make_inputs(kT0, metrics_math::kGuardFan));
  update(s, make_inputs(kT0 + kConfirmMs, metrics_math::kGuardFan));
  const int64_t deadline = s.deadline_ms;

  // 向上取整：刚起点要显示 30 而不是 29。
  CHECK(remaining_seconds(s, deadline - kCountdownMs) == kNotifySec, "刚起点显示满秒数");
  CHECK(remaining_seconds(s, deadline - 1) == 1, "剩 1ms 显示 1 秒");
  CHECK(remaining_seconds(s, deadline) == 0, "到期显示 0");
  CHECK(remaining_seconds(s, deadline + 5000) == 0, "过期后不出现负数");
  CHECK(remaining_percent(s, deadline - kCountdownMs, kNotifySec) == 100, "刚起点进度 100%");
  CHECK(remaining_percent(s, deadline, kNotifySec) == 0, "到期进度 0%");

  State idle;
  CHECK(remaining_seconds(idle, kT0) == 0, "未倒计时时剩余秒数为 0");
  CHECK(remaining_percent(idle, kT0, kNotifySec) == 0, "未倒计时时进度为 0");
}

void test_notify_sec_normalized() {
  State s;
  Inputs in = make_inputs(kT0, metrics_math::kGuardFan);
  in.notify_sec = 0;  // 手改配置写出 0：必须钳到下限，而不是「到点立刻睡」
  update(s, in);
  update(s, make_inputs(kT0 + kConfirmMs, metrics_math::kGuardFan));
  // 第二个 update 用的是默认 notify（30），这里单独再跑一遍带 0 的场景。
  State s2;
  Inputs in2 = make_inputs(kT0, metrics_math::kGuardFan);
  in2.notify_sec = 0;
  update(s2, in2);
  Inputs in3 = make_inputs(kT0 + kConfirmMs, metrics_math::kGuardFan);
  in3.notify_sec = 0;
  CHECK(update(s2, in3) == Event::CountdownStarted, "notify=0 仍能进入倒计时");
  CHECK(s2.deadline_ms == kT0 + kConfirmMs + metrics_math::kMinNotifySec * 1000,
        "notify=0 被钳到下限（不是立刻执行）");
}

// ───────────────────────── 状态文案 ─────────────────────────

void test_status_text() {
  State s;
  Inputs off = make_inputs(kT0, metrics_math::kGuardGpuTemp);
  off.enabled = false;
  CHECK(status_text(s, off).find("已关闭") != std::string::npos, "关闭态文案");

  Inputs outside = make_inputs(kT0, metrics_math::kGuardGpuTemp);
  outside.in_keep_awake_window = false;
  CHECK(status_text(s, outside).find("保持清醒") != std::string::npos, "窗口外文案说明只在时段内生效");

  Inputs idle = make_inputs(kT0, 0);
  CHECK(status_text(s, idle).find("未越线") != std::string::npos, "未越线文案");

  Inputs exceeding = make_inputs(kT0, metrics_math::kGuardGpuTemp);
  CHECK(status_text(s, exceeding).find("确认") != std::string::npos, "确认中文案");

  update(s, make_inputs(kT0, metrics_math::kGuardGpuTemp));
  update(s, make_inputs(kT0 + kConfirmMs, metrics_math::kGuardGpuTemp));
  Inputs counting = make_inputs(kT0 + kConfirmMs, metrics_math::kGuardGpuTemp);
  const std::string text = status_text(s, counting);
  CHECK(text.find("GPU 温度") != std::string::npos, "倒计时文案点到越线项");
  CHECK(text.find("30 秒") != std::string::npos, "倒计时文案带上剩余秒数");
}

// ───────────────────────── 执行闸门（先清保持清醒，再动作） ─────────────────────────
//
// 这条性质在界面上没有任何表现：写错了的症状是「休眠命令下发了、系统却不睡」或
// 「睡下去一瞬间又被顶回来」——只在守卫恰好抢在保持清醒窗口内触发时偶发。
// 因为 SetThreadExecutionState 按线程生效，UI 线程只能置标志、由调度线程（500ms 一拍）
// 落地，所以判据必须是「请求是否真的被撤下」这个**状态**，而不是「等了多久」这个**时间**。
void test_action_ready_gate() {
  constexpr int64_t kLimit = 5000;
  // 请求还挂着 → 绝不能动手（这正是「抢在撤下之前休眠」会踩的坑）。
  CHECK(!action_ready(true, kT0, kT0, kLimit), "请求未撤下时不允许执行");
  CHECK(!action_ready(true, kT0, kT0 + 1, kLimit), "刚决定完那一拍不允许执行");
  CHECK(!action_ready(true, kT0, kT0 + kLimit, kLimit), "恰好到达上限仍不允许（边界不算超时）");

  // 请求已撤下 → 立刻执行，不必再等。
  CHECK(action_ready(false, kT0, kT0, kLimit), "请求一撤下立刻允许执行");
  CHECK(action_ready(false, kT0, kT0 + kLimit * 10, kLimit), "已撤下时超时与否都允许");

  // 超时兜底：调度线程异常退出时不能把动作永久卡住（宁可照常执行，最多次被系统延后）。
  CHECK(action_ready(true, kT0, kT0 + kLimit + 1, kLimit), "超时后允许执行（兜底）");
}

}  // namespace

int main() {
  test_action_ready_gate();
  test_gating_blocks_everything();
  test_disarm_mid_countdown();
  test_confirm_required();
  test_fire_once();
  test_cooldown_then_rearm();
  test_cancel_requires_reconfirm();
  test_remaining_seconds_and_percent();
  test_notify_sec_normalized();
  test_status_text();

  if (g_fail == 0) {
    std::printf("\n[test_thermal_guard_math] ALL PASS\n");
    return 0;
  }
  std::printf("\n[test_thermal_guard_math] %d FAILED\n", g_fail);
  return 1;
}
