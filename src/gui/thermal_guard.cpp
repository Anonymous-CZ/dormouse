#include "gui/thermal_guard.h"

#include <windows.h>

#include <atomic>
#include <fstream>
#include <string>

#include "gui/commands.h"
#include "gui/metrics_host.h"
#include "gui/overlays.h"  // toast_queue()：越线/触发必须播报，不允许静默
#include "gui/runtime.h"
#include "gui/tray.h"
#include "gui/ui_ids.h"

namespace gui {
namespace thermal_guard {

namespace {

// 干跑开关（--debug-thermal）。进程级原子量：只由 main.cpp 的调试参数写、UI 线程读。
// 0 = 关闭；> 0 = 强制越线 + 放行门控 + 倒计时用这个秒数。
std::atomic<int> g_debug_thermal_sec{0};

// 触发后「等保持清醒请求被清掉」的兜底上限。正常路径在 500ms 内就会满足
//（调度线程 500ms 一拍），这个上限只防「调度线程已退出」这种异常情形把动作永久卡住。
constexpr int64_t kClearWaitLimitMs = 5000;

// 干跑（--debug-thermal）期间的落盘日志。
//
// 为什么要有它：这条链路的每一步都发生在 GUI 进程内部（Toast 画在隐藏的窗口上、气泡一闪而过），
// 而 GUI 子系统的 stderr 会被 ensure_console 重定向到 CONOUT$，外部脚本**抓不到**——
// 没有这条日志，「干跑通过了吗」只能靠肉眼盯屏幕，等于没有验收。
// 只在 debug_thermal_seconds() > 0 时写一行；正常路径一次文件操作都不做。
// 内容用 ASCII 措辞（避免脚本读日志时的编码问题）。
void debug_log(const std::string& line) {
  if (debug_thermal_seconds() <= 0) return;
  wchar_t dir[MAX_PATH] = {};
  if (GetTempPathW(MAX_PATH, dir) == 0) return;
  const std::wstring path = std::wstring(dir) + L"hibernate-ctl-thermal-debug.log";
  std::ofstream out(path.c_str(), std::ios::app);
  if (!out) return;
  out << line << "\n";
}

metrics_math::Thresholds thresholds_of(const MetricsState& m) {
  metrics_math::Thresholds t;
  t.guard_enabled = m.guard_enabled;
  t.cpu_max_c = m.cpu_max_c;
  t.gpu_max_c = m.gpu_max_c;
  t.fan_max_rpm = m.fan_max_rpm;
  t.notify_sec = m.notify_sec;
  t.trust_acpi_cpu = m.trust_acpi_cpu;
  return t;
}

// 走既有的「立即休眠 / 立即睡眠」倒计时通道（10 秒倒计时）——不另开一条电源执行路径。
// 用倒计时而不是直接挂起：万一用户就在机器前，他还有一次撤销的机会（与远程指令同一语义）。
void run_power_action(UiState& st, metrics_math::GuardAction action) {
  begin_power_countdown(st, metrics_math::guard_action_key(action), /*from_remote=*/true);
}

}  // namespace

void set_debug_thermal_seconds(int seconds) {
  g_debug_thermal_sec.store(seconds > 0 ? seconds : 0, std::memory_order_relaxed);
}

int debug_thermal_seconds() { return g_debug_thermal_sec.load(std::memory_order_relaxed); }

bool needs_metrics(const UiState& st, scheduler::SchedulerApp& app) {
  // 「开着守卫」还不够：只有真的处在保持清醒窗口内才需要读数（那是守卫唯一的作用区间）。
  // 窗口外多采一份纯属白花 CPU —— 与「开启声音锁才采集」同一条取舍。
  if (!st.metrics.guard_enabled) return false;
  return app.keep_awake_active();
}

void cancel(UiState& st) {
  auto& guard = st.metrics.guard;
  if (!thermal_guard_math::countdown_active(guard.state)) return;
  thermal_guard_math::cancel(guard.state);
  guard.action_pending = false;
  toast_queue().push("已取消高温保护动作", Tone::Neutral);
  runtime::invalidate();
}

void tick(UiState& st, scheduler::SchedulerApp& app) {
  auto& guard = st.metrics.guard;
  auto& m = st.metrics;

  const metrics_host::Snapshot snap = metrics_host::snapshot();
  const bool acpi_trusted = m.trust_acpi_cpu && snap.system.cpu_temp_trusted;

  thermal_guard_math::Inputs in;
  in.enabled = m.guard_enabled;
  in.in_keep_awake_window = app.keep_awake_active();
  in.notify_sec = m.notify_sec;
  in.now_ms = now_ms();
  in.exceeded_mask =
      snap.valid ? metrics_math::exceeded_metrics(snap.system, thresholds_of(m), acpi_trusted) : 0;

  // 干跑（--debug-thermal=N）：三处一并覆盖，只覆盖越线的话这条链路根本走不到（见头文件）。
  const int debug_sec = debug_thermal_seconds();
  if (debug_sec > 0) {
    in.enabled = true;
    in.in_keep_awake_window = true;
    in.exceeded_mask |= metrics_math::kGuardGpuTemp;
    in.notify_sec = debug_sec;
  }

  // 把判定输入镜像给绘制帧（页面不能自己去问调度器，见 ui_state.h 的注释）。
  guard.window_active = in.in_keep_awake_window;
  guard.exceeded_mask = in.exceeded_mask;

  const thermal_guard_math::Event event = thermal_guard_math::update(guard.state, in);
  if (debug_thermal_seconds() > 0) {
    static int last_phase = -1;
    static int last_mask = -1;
    const int phase = static_cast<int>(guard.state.phase);
    if (phase != last_phase || in.exceeded_mask != last_mask) {
      last_phase = phase;
      last_mask = in.exceeded_mask;
      debug_log("[thermal] t=" + std::to_string(in.now_ms) +
                " enabled=" + std::to_string(in.enabled ? 1 : 0) +
                " window=" + std::to_string(in.in_keep_awake_window ? 1 : 0) +
                " mask=" + std::to_string(in.exceeded_mask) +
                " phase=" + std::to_string(phase) + " event=" + std::to_string(static_cast<int>(event)));
    }
  }
  switch (event) {
    case thermal_guard_math::Event::CountdownStarted: {
      const std::string what = metrics_math::describe_guard_metrics(guard.state.exceeded_mask);
      // 三条通道同时播报（与既有提醒一致）：窗口内 Toast + 系统气泡。
      // 系统气泡在窗口最小化到托盘时同样可见 —— 而这正是本功能最需要起作用的场景
      //（人不在机器前，机器又放在散热不便的位置）。
      toast_queue().push("高温保护：" + what + " 越线，" +
                             std::to_string(thermal_guard_math::remaining_seconds(guard.state, in.now_ms)) +
                             " 秒后自动" +
                             std::string(m.guard_action == metrics_math::GuardAction::Sleep ? "睡眠"
                                                                                            : "休眠"),
                         Tone::Danger);
      // 系统气泡用 Alert 级别（带警告图标），并**同时**投递：窗口最小化到托盘时 Toast 看不见，
      // 而这正是本功能最需要起作用的场景（人不在机器前）。tray::notify 内部有队列与线程安全。
      tray::notify("高温保护已触发",
                   what + " 持续越线，将在 " +
                       std::to_string(metrics_math::normalize_notify_sec(m.notify_sec)) +
                       " 秒后自动进入" +
                       std::string(m.guard_action == metrics_math::GuardAction::Sleep ? "睡眠"
                                                                                       : "休眠") +
                       "（可在性能监控页取消）",
                   tray::NotifyLevel::Alert);
      runtime::invalidate();
      break;
    }
    case thermal_guard_math::Event::Fired: {
      // 决定执行，但**先不执行**：等保持清醒请求确实被撤掉（见下面的等待块）。
      guard.action_pending = true;
      guard.action_decided_ms = in.now_ms;
      // 只置标志，落地在调度线程（SetThreadExecutionState 按线程生效，UI 线程清不掉它）。
      app.request_end_keep_awake();
      toast_queue().push("高温保护：正在结束保持清醒，随后自动" +
                             std::string(m.guard_action == metrics_math::GuardAction::Sleep ? "睡眠"
                                                                                            : "休眠"),
                         Tone::Danger);
      runtime::invalidate();
      break;
    }
    case thermal_guard_math::Event::Disarmed:
      // 门控撤销（离开保持清醒窗口 / 用户关了开关）：静默收尾，不播报
      // —— 这多半是用户自己做的操作，再弹一条只会让人以为出了事。
      if (guard.action_pending) guard.action_pending = false;
      runtime::invalidate();
      break;
    default:
      break;
  }

  // 执行闸门：**等保持清醒请求真的被清掉**再做电源动作，而不是等一段时间。
  //   · 这是决定性条件：request_end_keep_awake 只置标志，调度线程下一拍（≤500ms）才真正
  //     调 SetThreadExecutionState(ES_CONTINUOUS)。抢在它之前挂起，系统会被自己那条
  //     ES_SYSTEM_REQUIRED 顶着不睡（或睡下瞬间被顶回来）。
  //   · 超时兜底只防「调度线程异常退出」把动作永久卡住 —— 那种情况下宁可照常执行
  //     （最多是这次休眠被系统延后，比永远不动手安全）。
  if (guard.action_pending) {
    // 闸门本身是纯函数（可单测）：判据是「请求是否真的被撤下」而不是「等了多久」。
    const bool still_active = app.keep_awake_active();
    if (thermal_guard_math::action_ready(still_active, guard.action_decided_ms, in.now_ms,
                                         kClearWaitLimitMs)) {
      guard.action_pending = false;
      debug_log("[thermal] keep-awake cleared (still_active=" + std::to_string(still_active ? 1 : 0) +
                ") -> run power action");
      run_power_action(st, m.guard_action);
    }
  }
}

}  // namespace thermal_guard
}  // namespace gui
