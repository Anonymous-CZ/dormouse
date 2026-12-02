// 高温守卫的纯逻辑状态机（不依赖 windows.h / GDI+ / 调度器，可由单测独立链接）。
//
// 需求（todo 第 9 条）：在「系统自动保持唤醒」的时间段内设一条警戒线，默认风扇 > 3000 或
// CPU/GPU 温度任一 > 80℃，在右下角提醒，30 秒后自动进入休眠/睡眠；参数可调、可手动关闭；
// 仅在唤醒成功后的保持唤醒时间段内启用（该时段本身可改）。
//
// 为什么必须单独成文件：这段判定错了的后果是「不该睡的时候睡了」与「该睡的时候没睡」，
// 而两者在界面上都只表现为「没反应」或「屏幕突然黑了」—— 没有断言就只能靠人肉偶遇。
// 六条契约逐条钉在 test_thermal_guard_math 里：
//   1) 开关关闭时**永不**触发（哪怕读数爆表）；
//   2) 不在保持清醒窗口内**永不**触发（这是需求里「仅在该时间段内启用」的落点）；
//   3) 越线要**持续确认**才进入倒计时 —— 一拍尖峰不该让整台机器睡过去；
//   4) 倒计时到期才 Fire，且只 Fire 一次；
//   5) 取消之后必须**重新确认**，不能立刻又起一次倒计时（否则用户点取消等于没点）；
//   6) 触发后有冷却 —— 否则「唤醒后仍然很热」会变成「醒来 30 秒又睡」的死循环。
#pragma once

#include <cstdint>
#include <string>

#include "metrics_math.h"

namespace gui {
namespace thermal_guard_math {

// 越线持续多久才进入倒计时。取 10 秒：足够滤掉采样尖峰与瞬时负载冲高
//（GPU 温度在负载起落瞬间会冲高十几度），又远短于「烧到危险温度」的时间尺度。
inline constexpr int kConfirmSec = 10;

// 触发后的冷却。系统睡下去之后本来就没有 tick，这个冷却是为「唤醒后仍然很热」准备的：
// 没有它会在每次唤醒后立刻又布防一次倒计时，形成「醒来 → 30 秒 → 又睡」的循环，
// 用户会以为机器坏了。冷却结束后若仍然越线，守卫会正常再次介入。
inline constexpr int kCooldownSec = 600;

enum class Phase {
  Idle,       // 待命：等越线确认
  Countdown,  // 已越线，正在走提醒倒计时（期间只有「取消」这一条出路）
  Cooldown,   // 刚触发过（或刚被取消后进入的静默期）
};

struct Inputs {
  bool enabled = false;               // 用户开关（「监控可手动关闭」）
  bool in_keep_awake_window = false;  // 门控：wake_keepawake::is_active
  int exceeded_mask = 0;              // metrics_math::exceeded_metrics 的结果（0 = 未越线）
  int notify_sec = metrics_math::kDefaultNotifySec;
  int64_t now_ms = 0;
};

struct State {
  Phase phase = Phase::Idle;
  // 最近一次「进入倒计时」时锁定的越线项（按钮文案、提醒浮层与云端事件都用它）。
  // 刻意不在 Fire 时清掉：触发后的提醒文案仍要说清「是哪几项越线」。
  int exceeded_mask = 0;
  int64_t deadline_ms = 0;         // 倒计时到期时刻（仅 Countdown 有意义）
  int64_t cooldown_until_ms = 0;   // 冷却结束时刻（仅 Cooldown 有意义）
  // 越线确认计时。复用预警去抖的同一份实现 —— 「持续多久才算数」这个口径全工程只有一处。
  metrics_math::AlertDebounce confirm;
};

enum class Event {
  None,
  CountdownStarted,  // 开始提醒倒计时（播报 + 弹浮层）
  Fired,             // 倒计时到期 → 执行休眠/睡眠（**先清执行状态请求**，见调度器）
  Cancelled,         // 用户点了取消（按钮 / Esc）
  Disarmed,          // 在途倒计时被门控撤销（离开保持清醒窗口 / 用户关了开关）
};

// 推进一步。输入全部来自快照，本函数无副作用、不碰系统。
inline Event update(State& state, const Inputs& in) {
  // 门控优先：开关关闭或不在保持清醒窗口内 → 一切在途判定作废。
  // 确认计时也要清：否则用户离开窗口再回来时，之前的「欠账」会让倒计时立刻起来，
  // 而按需求它应该从重新越线的那一刻开始算。
  if (!in.enabled || !in.in_keep_awake_window) {
    state.confirm = metrics_math::AlertDebounce{};
    if (state.phase == Phase::Countdown) {
      state.phase = Phase::Idle;
      state.deadline_ms = 0;
      state.exceeded_mask = 0;
      return Event::Disarmed;
    }
    return Event::None;
  }

  if (state.phase == Phase::Cooldown) {
    if (in.now_ms >= state.cooldown_until_ms) {
      state.phase = Phase::Idle;
      state.cooldown_until_ms = 0;
      state.confirm = metrics_math::AlertDebounce{};
    }
    return Event::None;
  }

  if (state.phase == Phase::Countdown) {
    if (in.now_ms >= state.deadline_ms) {
      state.phase = Phase::Cooldown;
      state.cooldown_until_ms = in.now_ms + static_cast<int64_t>(kCooldownSec) * 1000;
      state.deadline_ms = 0;
      state.confirm = metrics_math::AlertDebounce{};
      return Event::Fired;  // exceeded_mask 保留（触发后的文案还要用它）
    }
    return Event::None;
  }

  // Idle：等越线持续够久。release_ms 传 0 是因为这里从不把 breached 置成 true
  //（确认期满就直接转 Countdown 并清计时），回落路径根本不会走到。
  const auto edge = metrics_math::update_alert(state.confirm, in.exceeded_mask != 0, in.now_ms,
                                               kConfirmSec * 1000, 0);
  if (edge == metrics_math::AlertEdge::Raised) {
    state.phase = Phase::Countdown;
    state.exceeded_mask = in.exceeded_mask;
    state.deadline_ms = in.now_ms +
                        static_cast<int64_t>(metrics_math::normalize_notify_sec(in.notify_sec)) * 1000;
    state.confirm = metrics_math::AlertDebounce{};  // 已消费掉这次确认
    return Event::CountdownStarted;
  }
  return Event::None;
}

// 用户取消（按钮 / Esc）。**必须清掉确认计时**：只把 phase 退回 Idle 的话，
// 下一次 update 会在同一拍立刻重新确认并再起一次倒计时，用户会以为「取消按钮没用」。
inline void cancel(State& state) {
  state.phase = Phase::Idle;
  state.deadline_ms = 0;
  state.exceeded_mask = 0;
  state.confirm = metrics_math::AlertDebounce{};
}

inline bool countdown_active(const State& state) { return state.phase == Phase::Countdown; }

// ── 执行闸门：先清保持清醒请求，再执行电源动作 ──
//
// 为什么单独抽成纯函数：这条性质在**界面上没有任何表现**。写错了的症状是
// 「休眠命令下发了、系统却不睡」或「睡下去一瞬间又被顶回来」——只在守卫恰好抢在
// 保持清醒窗口内触发时偶发，靠人肉几乎不可能稳定复现，只能靠断言钉住。
//
// 判定用「请求是否真的被撤下」而不是「等了多久」：`SetThreadExecutionState` 按线程生效，
// ES_SYSTEM_REQUIRED 挂在调度线程上，UI 线程只能置标志（见 scheduler::request_end_keep_awake），
// 落地时间取决于调度线程（500ms 一拍）—— 时间是不确定量，状态才是确定量。
//
// 超时兜底只防「调度线程异常退出」把动作永久卡住：那种情况下宁可照常执行
//（最多这次休眠被系统延后，比永远不动手安全）。
inline bool action_ready(bool keep_awake_active, int64_t decided_ms, int64_t now_ms,
                         int64_t limit_ms) {
  if (!keep_awake_active) return true;
  return now_ms - decided_ms > limit_ms;
}

// 倒计时剩余秒数（向上取整；不在倒计时时返回 0）。
// 向上取整是契约：刚起点要显示 30 而不是 29（与唤醒页的剩余秒数同一约定）。
inline int remaining_seconds(const State& state, int64_t now_ms) {
  if (state.phase != Phase::Countdown) return 0;
  const int64_t remain = state.deadline_ms - now_ms;
  return remain > 0 ? static_cast<int>((remain + 999) / 1000) : 0;
}

inline int remaining_percent(const State& state, int64_t now_ms, int notify_sec) {
  if (state.phase != Phase::Countdown) return 0;
  const int total = metrics_math::normalize_notify_sec(notify_sec) * 1000;
  const int64_t remain = state.deadline_ms - now_ms;
  if (remain <= 0) return 0;
  const int percent = static_cast<int>(remain * 100 / total);
  return percent > 100 ? 100 : percent;
}

// 卡片里的状态行文案。界面不自写措辞（与 sound_lock_status_text 同一约定）。
inline std::string status_text(const State& state, const Inputs& in) {
  if (!in.enabled) return "已关闭（监控不会触发任何动作）";
  if (!in.in_keep_awake_window) {
    return "待命：仅在「唤醒后保持清醒」时段内生效（该时段在唤醒页调整）";
  }
  switch (state.phase) {
    case Phase::Countdown: {
      const int seconds = remaining_seconds(state, in.now_ms);
      return "越线：" + metrics_math::describe_guard_metrics(state.exceeded_mask) +
             "，将在 " + std::to_string(seconds) + " 秒后执行";
    }
    case Phase::Cooldown: {
      const int64_t remain = state.cooldown_until_ms - in.now_ms;
      const int minutes = remain > 0 ? static_cast<int>((remain + 59999) / 60000) : 0;
      return "已触发过，冷却中（约 " + std::to_string(minutes) + " 分钟）";
    }
    case Phase::Idle:
    default:
      return in.exceeded_mask != 0 ? "越线确认中…" : "监控中（未越线）";
  }
}

}  // namespace thermal_guard_math
}  // namespace gui
