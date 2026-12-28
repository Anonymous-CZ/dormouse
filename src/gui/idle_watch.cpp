#include "gui/idle_watch.h"

#include <windows.h>

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "gui/commands.h"
#include "gui/display_host.h"
#include "gui/edit_fields.h"
#include "gui/overlays.h"
#include "gui/runtime.h"
#include "gui/settings_host.h"
#include "gui/tray.h"
#include "power.h"

namespace gui::idle_watch {

namespace {

using idle_watch_math::Action;

// 当前键鼠空闲毫秒数。GetLastInputInfo 是每拍唯一的系统调用（微秒级），
// 因此「功能开着但一直有人在用」这条路径上的开销可以忽略。
// 用无符号相减再转有符号：GetTickCount 会在 49.7 天回绕（与 diagnose_power 同一处理）。
int64_t read_idle_ms() {
  LASTINPUTINFO li{sizeof(li)};
  if (!GetLastInputInfo(&li)) return 0;
  return static_cast<int64_t>(GetTickCount() - li.dwTime);
}

// 远程桌面会话（RDP）：本功能一律不动作 —— 息屏 / 锁屏会把远程使用者挡在门外，
// 收益远小于代价（与 spec 的「边界与已知限制」一致）。
bool in_remote_session() { return GetSystemMetrics(SM_REMOTESESSION) != 0; }

// 本进程实际生效的阈值：--debug-idle 只写 debug_idle_minutes 这个内存覆盖，不碰 minutes
// （后者是 persist() 序列化的配置值，写进去就会被落盘成用户的配置）。
int effective_minutes(const IdleWatchState& iw) {
  return iw.debug_idle_minutes > 0 ? iw.debug_idle_minutes : iw.minutes;
}

// 活动来源与动作执行都要播报两条通道：用户在电脑前时看窗口内 Toast，不在时看托盘气泡
// （进操作中心，回来能看到发生过什么）。与 power_alert / 电源倒计时的播报策略一致。
void announce(const std::string& text, const std::string& detail) {
  toast_queue().push(text, Tone::Caution);
  tray::notify(text, detail, tray::NotifyLevel::Alert);
}

void reset_probe_bookkeeping(IdleWatchState& iw) {
  iw.probing = false;
  iw.probing_since_ms = 0;
  iw.last_probe_ms = 0;
  iw.last_powercfg_ms = 0;
  iw.have_verdict = false;
  iw.verdict_active = false;
  iw.verdict_at_ms = 0;
  iw.probe_reason.clear();
  // powercfg_available 刻意**不**清：它记录的是「这台机器上第 3 层能不能用」，
  // 与本次探测无关，清了等于每次都白起一个注定失败的 powercfg 进程。
}

// 把 UiState 里的探测记账打包成判定入参。tick 与 status_line 共用一份，避免两处各拼一遍
// 字段顺序 —— ProbeInputs 有 8 个同类型字段，顺序写反了编译器一声不吭。
idle_watch_math::ProbeInputs probe_inputs_of(const IdleWatchState& iw) {
  return idle_watch_math::ProbeInputs{iw.probing,          iw.probing_since_ms,
                                      iw.last_probe_ms,    iw.last_powercfg_ms,
                                      iw.powercfg_available, iw.have_verdict,
                                      iw.verdict_active,   iw.verdict_at_ms};
}

// 逐屏真值 → (index → 百分比)；读不到的屏记 -1（恢复判据据此跳过它）。
std::vector<std::pair<int, int>> current_brightness(const DisplayPageState& dp) {
  std::vector<std::pair<int, int>> out;
  for (const auto& monitor : dp.monitors) {
    out.push_back({monitor.index, display::brightness_percent(monitor)});
  }
  return out;
}

// 执行「调低全部显示器亮度」。调用前必须已经拿到过真值（见 start_action 的预热分支）。
void apply_dim(UiState& st) {
  auto& iw = st.idle_watch;
  iw.pre_dim = current_brightness(st.display);
  if (iw.pre_dim.empty()) {
    // 理论上不可达（start_action 已经确认过有可调屏），兜底：不动作、也不标记 dimmed，
    // 免得之后「恢复」把一份空基线当成真值往下发。
    iw.pending_dim = false;
    return;
  }
  st.display.error.clear();
  display_host::request_apply(display_host::ReqKind::SetBrightness, iw.dim_percent, -1);
  iw.dimmed = true;
  iw.dim_landed = false;
  iw.dim_requested_at_ms = now_ms();
  iw.pending_dim = false;
  announce("因闲置已调低全部显示器亮度",
           "到 " + std::to_string(iw.dim_percent) + "%；移动鼠标或按键即恢复");
  runtime::invalidate();
}

// 调低的写入结果是否已经落地。没落地就恢复亮度是错的：apply_dim 先乐观置 dimmed，
// 而 DDC/WMI 写入要数百毫秒，这期间 dp.monitors 还是**调低前**的真值，
// restore_targets 会把每块屏都判成「用户自己改过」→ 空集 → dimmed 被无条件清掉，
// 屏幕留在暗处却再也等不到恢复（本工程最恨的「静默失效」）。
bool restore_ready(const IdleWatchState& iw, int64_t now) {
  if (!iw.dimmed || iw.dim_landed) return true;
  if (iw.dim_requested_at_ms <= 0) return true;
  return now - iw.dim_requested_at_ms >= idle_watch_math::kDimSettleMs;
}

void restore_brightness(UiState& st) {
  auto& iw = st.idle_watch;
  const auto targets = idle_watch_math::restore_targets(
      iw.pre_dim, iw.dim_percent, current_brightness(st.display));
  iw.dimmed = false;
  iw.pre_dim.clear();
  if (targets.empty()) return;  // 用户在调低期间自己改回去了：没什么可恢复的，也别播报
  display_host::request_restore_brightness(targets);
  // 这里刻意**不**推「已恢复亮度」的乐观 Toast：批量写入可能失败（DDC/CI 不响应），
  // 那时 window.cpp 的通用结果路径还会推一条「恢复亮度失败（…）」，用户会看到
  // 「已恢复亮度」紧接着「恢复亮度失败」。亮度是否回来，用户看着屏幕就知道；
  // 失败也已经通过 has_monitors/ok=false 那条既有路径如实暴露。
  runtime::invalidate();
}

// 起「息屏」：复用既有的单按钮息屏状态机，只是来源是闲置。
void arm_monitor_off(UiState& st) {
  st.idle_watch.monitor_off_done = true;
  begin_monitor_off_countdown(st);
  announce("因闲置立即息屏", "3 秒内点击息屏按钮可点亮");
}

void arm_lock(UiState& st) {
  auto& iw = st.idle_watch;
  iw.lock_pending = true;
  iw.lock_deadline_ms = now_ms() + idle_watch_math::kLockCountdownMs;
  // 与息屏的反悔窗口完全同一套判定语义：基线留到下一拍再采（见 monitor_off_countdown.h
  // 头部的第一个坑 —— 「起倒计时的那次操作本身就是一次输入」）。
  iw.lock_have_baseline = false;
  iw.lock_input_tick = 0;
  iw.lock_cancelled_at_ms = 0;
  announce("因闲置 10 秒后锁屏", "任意键鼠输入可取消");
  runtime::invalidate();
}

// 探测结论为「无活动」时执行动作。
void start_action(UiState& st) {
  auto& iw = st.idle_watch;
  // 在途对话框（Grace 倒计时 / 升级进度）：机器马上就要断电或重启，再叠一个「N 秒后息屏 /
  // 锁屏」只会互相打架。跳过这一次，对话框关掉后的下一拍自然会再来。
  if (st.dialog.is_open()) return;

  if (iw.action == Action::Dim) {
    if (!display::any_brightness_supported(st.display.monitors)) {
      // 两种情况在这里分流：
      //   1) 真值还没读过（从没打开过显示页）→ 先预热一次，结果回来再调低；
      //   2) 读过了但一块屏都不支持亮度 → 如实提示（静默不生效是最难查的缺陷）。
      if (st.display.monitors.empty()) {
        iw.pending_dim = true;
        request_display_refresh(st);
        return;
      }
      st.display.error = "本机没有支持亮度调节的显示器，闲置动作无法执行";
      announce("闲置检测无法执行", "本机没有支持亮度调节的显示器");
      // 置闩锁：不置的话下一轮探测（30 秒后）会走到同一处播报，一夜刷出上千条通知。
      iw.action_unavailable_logged = true;
      return;
    }
    apply_dim(st);
    return;
  }
  if (iw.action == Action::MonitorOff) {
    arm_monitor_off(st);
    return;
  }
  if (iw.action == Action::Lock) arm_lock(st);
}

void tick_lock_countdown(UiState& st, int64_t now) {
  auto& iw = st.idle_watch;
  if (!iw.lock_pending) return;
  LASTINPUTINFO li{sizeof(li)};
  const unsigned tick = GetLastInputInfo(&li) ? li.dwTime : 0;
  switch (idle_watch_math::evaluate_countdown(iw.lock_pending, now, iw.lock_deadline_ms,
                                              iw.lock_have_baseline, iw.lock_input_tick, tick)) {
    case idle_watch_math::LockTick::EstablishBaseline:
      iw.lock_input_tick = tick;
      iw.lock_have_baseline = true;
      break;
    case idle_watch_math::LockTick::Cancel:
      cancel_countdown(st, /*by_input=*/true);
      break;
    case idle_watch_math::LockTick::Fire: {
      iw.lock_pending = false;
      iw.lock_have_baseline = false;
      iw.lock_deadline_ms = 0;
      if (!power::lock_workstation()) {
        // 与「本机没有可调显示器」同一类：动作执行不了，如实播报一次并置闩锁，
        // 否则每 ~40 秒（下一轮探测 + 10 秒倒计时）会再来一遍「因闲置 10 秒后锁屏 → 锁屏失败」。
        toast_queue().push("锁屏失败（系统拒绝了 LockWorkStation 请求）", Tone::Danger);
        iw.action_unavailable_logged = true;
        runtime::invalidate();
      } else {
        // 锁屏后本进程仍在跑（心跳继续），把探测记账清干净：解锁回来必然有输入，
        // 空闲时长会归零，不会立刻又起一次动作。
        reset_probe_bookkeeping(iw);
      }
      break;
    }
    case idle_watch_math::LockTick::Wait:
    case idle_watch_math::LockTick::Idle:
      break;
  }
}

}  // namespace

void cancel_countdown(UiState& st, bool by_input) {
  auto& iw = st.idle_watch;
  if (!iw.lock_pending) return;
  iw.lock_pending = false;
  iw.lock_have_baseline = false;
  iw.lock_deadline_ms = 0;
  if (by_input) {
    iw.lock_cancelled_at_ms = now_ms();
    toast_queue().push("已取消锁屏", Tone::Success);
  }
  runtime::invalidate();
}

bool has_subsecond_content(const UiState& st) {
  const auto& iw = st.idle_watch;
  return iw.lock_pending || monitor_off_hint_active(st.display, now_ms()) ||
         (iw.lock_cancelled_at_ms > 0 &&
          now_ms() - iw.lock_cancelled_at_ms < idle_watch_math::kCancelledHintMs);
}

bool hint_active(const UiState& st, int64_t now) {
  const auto& iw = st.idle_watch;
  if (iw.lock_pending) return true;
  return iw.lock_cancelled_at_ms > 0 &&
         now - iw.lock_cancelled_at_ms < idle_watch_math::kCancelledHintMs;
}

std::string status_line(const UiState& st, int64_t now) {
  const auto& iw = st.idle_watch;
  idle_watch_math::StatusInputs in;
  in.action = iw.action;
  // 状态行要如实反映**生效**阈值：调试跑时读配置值会显示成 10 分钟，与看到的动作对不上。
  in.minutes = effective_minutes(iw);
  in.dim_percent = iw.dim_percent;
  in.idle_ms = iw.idle_ms;
  in.host_running = display_host::running();
  in.remote_session = GetSystemMetrics(SM_REMOTESESSION) != 0;
  in.probing = iw.probing;
  in.probe_active =
      idle_watch_math::verdict_fresh(probe_inputs_of(iw), now) && iw.verdict_active;
  in.probe_reason = iw.probe_reason;
  in.powercfg_available = iw.powercfg_available;
  in.dimmed = iw.dimmed;
  in.countdown_pending = iw.lock_pending || st.display.monitor_off_pending;
  in.countdown_remaining_sec =
      iw.lock_pending
          ? static_cast<int>((std::max<int64_t>(0, iw.lock_deadline_ms - now) + 999) / 1000)
          : monitor_off_remaining_seconds(st.display, now);
  in.cancelled_hint = iw.lock_cancelled_at_ms > 0 &&
                      now - iw.lock_cancelled_at_ms < idle_watch_math::kCancelledHintMs;
  // 倒计时在途时动作名要跟着当前在途的那一个走（息屏倒计时期间 action 可能是别的档）。
  if (st.display.monitor_off_pending && !iw.lock_pending) {
    in.action = Action::MonitorOff;
  }
  return idle_watch_math::status_text(in);
}

void on_probe_result(UiState& st, bool active, const std::string& reason, bool skip,
                     bool powercfg_available) {
  auto& iw = st.idle_watch;
  // 这个结论还属不属于我们：探测请求走的是**覆盖式**的 apply 槽，发出后撤不回来，
  // 结果可能在几百毫秒后才到，而期间任何一条作废路径（用户输入 / 远程会话 /
  // 动作改档 / apply_idle_watch）都会把 probing 清掉 —— 那些路径清的就是这一位。
  if (!iw.probing) return;
  iw.probing = false;
  iw.probing_since_ms = 0;
  // 单调闩锁：只允许「真的试过第 3 层且失败」把可用性钉成 false，且永不复位、永不被
  // skip 结论钉死（skip = 锁屏 / 非交互桌面，那时根本没探过第 3 层）。
  if (!skip && !powercfg_available) iw.powercfg_available = false;
  if (skip) {
    // 锁定 / 无交互桌面：没人看屏幕，不动作，也不要把这次当成「无活动」结论
    // （解锁时的输入会把空闲时长归零，下一轮重新开始）。
    iw.have_verdict = false;
    iw.verdict_active = false;
    iw.probe_reason.clear();
    runtime::invalidate();
    return;
  }
  iw.have_verdict = true;
  iw.verdict_active = active;
  iw.verdict_at_ms = now_ms();
  iw.probe_reason = reason;
  // 执行前还要重验一次前提：从入队到落地之间用户可能已经回来了（见上面「结论迟到」的说明），
  // 不能拿一份前提已失效的结论去动用户的屏幕。
  const int64_t idle_ms = read_idle_ms();
  iw.idle_ms = idle_ms;
  if (!active && iw.action != Action::Off && effective_minutes(iw) > 0 && !iw.dimmed &&
      !iw.monitor_off_done && !iw.action_unavailable_logged && !iw.lock_pending &&
      !st.display.monitor_off_pending && idle_watch_math::is_idle(idle_ms, effective_minutes(iw))) {
    start_action(st);
  }
  runtime::invalidate();
}

void tick(UiState& st) {
  auto& iw = st.idle_watch;
  const int64_t now = now_ms();

  tick_lock_countdown(st, now);
  // 息屏倒计时由 commands::tick_monitor_off_countdown 推进（window.cpp 调用），这里不重复。

  if (iw.action == Action::Off || iw.minutes <= 0) {
    // 关掉功能时要清掉运行态：否则残留的基线 / 倒计时会在下次打开时乱来。
    if (restore_ready(iw, now)) restore_brightness(st);
    if (iw.have_verdict || iw.probing) reset_probe_bookkeeping(iw);
    iw.monitor_off_done = false;
    iw.action_unavailable_logged = false;
    iw.idle_ms = 0;
    return;
  }

  // 远程桌面会话：不动作（并把我们调低过的亮度恢复回去），状态行会说明原因。
  if (in_remote_session()) {
    if (restore_ready(iw, now)) restore_brightness(st);
    if (iw.have_verdict || iw.probing) reset_probe_bookkeeping(iw);
    iw.monitor_off_done = false;
    iw.action_unavailable_logged = false;
    iw.idle_ms = 0;
    return;
  }

  iw.idle_ms = read_idle_ms();
  const bool idle = idle_watch_math::is_idle(iw.idle_ms, effective_minutes(iw));

  // 用户在操作：亮度恢复到基线，探测记账清零（下次到阈值要重新确认一遍）。
  if (!idle) {
    if (restore_ready(iw, now)) restore_brightness(st);
    if (iw.have_verdict || iw.probing) reset_probe_bookkeeping(iw);
    iw.monitor_off_done = false;
    iw.action_unavailable_logged = false;
    return;
  }

  // 探测在途超时（apply 槽被用户操作顶掉时结果永远不会回来）：清掉标记，让节流重新放行，
  // 否则 probing 会永久为真、功能静默失效。
  if (iw.probing && idle_watch_math::probe_timed_out(iw.probing_since_ms, now)) {
    iw.probing = false;
    iw.probing_since_ms = 0;
  }

  // 动作已生效（调低了 / 息过一次 / 倒计时在途）或已提示过无法执行：等用户回来或倒计时到点。
  if (iw.dimmed || iw.monitor_off_done || iw.action_unavailable_logged || iw.lock_pending ||
      st.display.monitor_off_pending) {
    return;
  }

  // 真值预热回来后的补执行（Dim 需要基线才能恢复）。动作必须**仍**是「调低」：
  // 预热期间用户可能已经切到别的档，那时再调低就是替用户执行一个没选的动作。
  if (iw.pending_dim) {
    if (iw.action != Action::Dim) {
      iw.pending_dim = false;  // 换档由 set_action 负责收尾，这里只把过期的预热作废
      return;
    }
    if (display::any_brightness_supported(st.display.monitors)) {
      apply_dim(st);
    } else if (!st.display.monitors.empty()) {
      iw.pending_dim = false;
      announce("闲置检测无法执行", "本机没有支持亮度调节的显示器");
      // 与 start_action 的同一处提示共用一个闩锁，避免两条入口各自刷屏。
      iw.action_unavailable_logged = true;
    }
    return;
  }

  const idle_watch_math::ProbeInputs in = probe_inputs_of(iw);
  if (idle_watch_math::verdict_blocks_action(in, now)) return;  // 有活动：等下一次探测

  const idle_watch_math::ProbePlan plan = idle_watch_math::plan_probe(in, now);
  if (!plan.probe) return;

  if (!display_host::running()) return;  // 探测不可用（离屏 / 无窗口模式）：fail-safe 不动作
  iw.probing = true;
  iw.probing_since_ms = now;
  iw.last_probe_ms = now;
  if (plan.allow_powercfg) iw.last_powercfg_ms = now;
  display_host::request_probe_activity(plan.allow_powercfg);
}

void set_action(UiState& st, idle_watch_math::Action action) {
  auto& iw = st.idle_watch;
  if (iw.action == action) return;
  // 先收尾旧的「调低」，再换档。写入还没落地时**不**恢复（见 restore_ready）：那一拍
  // dp.monitors 仍是调低前的真值，恢复只会在空集上把 dimmed 清掉、屏幕永远留在暗处。
  // 未落地的收尾交回给 tick 的 !idle / 关闭 / 远程分支（同一套 settle 判据），
  // 不要在这里替它清掉落地判据。
  if (restore_ready(iw, now_ms())) restore_brightness(st);
  cancel_countdown(st, /*by_input=*/false);
  iw.action = action;
  // 属于旧动作的运行态一律作废：息屏闩锁 / 过期提示 / 过期的真值预热
  // （预热是替「调低」做的，用户切档后再拿它调低就是执行没选的动作）。
  iw.monitor_off_done = false;
  iw.action_unavailable_logged = false;
  iw.pending_dim = false;
  // 落地判据只在恢复真的发生过（dimmed 已被 restore_brightness 清掉）时才作废：
  // dimmed 仍为真说明这一拍被「写入未落地」挡住了，此时清掉 dim_requested_at_ms 会让
  // 下一拍 restore_ready 立刻放行、拿着调低前的真值再误恢复一次。等 tick 的分支在
  // 落地后真的恢复完，这两个字段也就没用了（apply_dim 每次都会重设）。
  if (!iw.dimmed) {
    iw.dim_landed = false;
    iw.dim_requested_at_ms = 0;
  }
  // apply_idle_watch 里已经会把探测记账作废（阈值 / 目标 / 动作变了，旧结论一律不作数）。
  settings_host::apply_idle_watch(st);
  settings_host::schedule_persist(st);
  toast_queue().push(std::string("闲置检测：") + idle_watch_math::action_label(action),
                     Tone::Success);
  runtime::invalidate();
}

bool apply_minutes(UiState& st) {
  auto& iw = st.idle_watch;
  if (auto text = edit_fields::text_of("idle_minutes")) iw.minutes_text = *text;
  int minutes = 0;
  if (!idle_watch_math::parse_minutes(iw.minutes_text, minutes)) {
    toast_queue().push("请输入 1~120 的整数分钟", Tone::Danger);
    runtime::invalidate();
    return false;
  }
  iw.minutes = minutes;
  settings_host::apply_idle_watch(st);
  settings_host::schedule_persist(st);
  toast_queue().push("闲置判定改为 " + std::to_string(minutes) + " 分钟", Tone::Success);
  runtime::invalidate();
  return true;
}

bool apply_dim_percent(UiState& st) {
  auto& iw = st.idle_watch;
  if (auto text = edit_fields::text_of("idle_dim_percent")) iw.dim_percent_text = *text;
  int percent = 0;
  if (!idle_watch_math::parse_dim_percent(iw.dim_percent_text, percent)) {
    toast_queue().push("请输入 0~50 的整数百分比", Tone::Danger);
    runtime::invalidate();
    return false;
  }
  iw.dim_percent = percent;
  settings_host::apply_idle_watch(st);
  settings_host::schedule_persist(st);
  toast_queue().push("闲置调低目标改为 " + std::to_string(percent) + "%", Tone::Success);
  runtime::invalidate();
  return true;
}

}  // namespace gui::idle_watch
