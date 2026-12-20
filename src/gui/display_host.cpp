// 显示与音量页后台执行器实现。线程模型与契约见 display_host.h。
#include "gui/display_host.h"

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#include <shellapi.h>  // SHQueryUserNotificationState（系统忙 / 全屏 / 演示模式）

#include "gui/idle_watch_math.h"  // display_section_has_requests
#include "power.h"
#include "volume.h"

namespace gui {
namespace display_host {

namespace {

// ── 跨线程共享（全部访问都在 g_mutex 保护下） ──
std::mutex g_mutex;
std::condition_variable g_cv;
std::thread g_worker;

bool g_stop = false;
HWND g_hwnd = nullptr;
UINT g_msg_result = 0;

// 覆盖式请求槽：刷新与操作各一个独立槽位。
// 刻意不共用一个槽：否则拖动滑块后紧跟着的一次「刷新显示」会把用户的改动顶掉，
// 表现为「调了音量但没生效」。操作永远优先于刷新执行。
struct ApplyRequest {
  ReqKind kind = ReqKind::SetVolume;
  int arg = 0;
  int monitor_index = -1;
  // 逐软件音量的目标键（只有 SetSessionVolume / SetSessionMute 用）：
  // pid == 0 表示系统声音会话；执行时按键重新查找会话，见 request_session_apply 的说明。
  uint32_t pid = 0;
  std::string session_id;
  // 闲置检测：探测请求是否允许做第 3 层（powercfg）。
  bool allow_powercfg = true;
  // 批量亮度写回的载荷（index → 百分比）。只有 RestoreBrightness 用。
  std::vector<std::pair<int, int>> levels;
  AutomationApply automation;
  uint64_t seq = 0;  // 入队时分配的请求序号，原样写回结果
};

bool g_has_refresh = false;
// 刷新槽的种类：全量（主音量 + 逐屏亮度）或只枚举会话。
// 展开软件音量列表只要会话，不该顺手做一轮 DDC/WMI 读取（单屏读可阻塞数百毫秒）。
ReqKind g_refresh_kind = ReqKind::Refresh;
uint64_t g_refresh_seq = 0;  // 在途刷新的请求序号（与 g_has_refresh 同生命周期）
bool g_has_apply = false;
ApplyRequest g_apply;

// 请求序号发号器：入队时在锁内自增，只增不减（不复位，跨 start/stop 也保持单调，
// 免得复活后的旧序号与新序号比大小得出错误结论）。
uint64_t g_req_seq = 0;

// 「默认播放设备是否被换掉」的基线（锁内读写）。
// 只在**空闲拍**（1s 没有任何请求）里比对一次：换设备不产生任何请求，但页面上的音量与会话
// 真值都属于上一台设备，不主动作废的话用户切换扬声器后看到的还是上一台的数字。
std::string g_render_device_id;

// 空闲拍的间隔。1s 是「够快」与「别白醒」之间的折中：切换设备后最坏 1 秒就会自动重读，
// 而这一拍只多做一次 GetDefaultAudioEndpoint（微秒级，与 sound_lock 每 2s 的端点检查同源）。
constexpr int kDeviceWatchIntervalMs = 1000;

bool g_result_ready = false;
Snapshot g_result;

Snapshot make_base(ReqKind kind) {
  Snapshot s;
  s.kind = kind;
  return s;
}

// ── 以下全部在工作线程上执行（每次调用自带 COM 初始化，见 volume.cpp / display.cpp） ──

// 会话枚举（逐软件音量的全量真值 + 枚举是否成功）。do_refresh 与 do_refresh_sessions 共用。
void fill_sessions(Snapshot& s) {
  s.has_sessions = true;
  bool ok = false;
  s.sessions = volume::list_sessions(&ok);
  s.sessions_ok = ok;
}

Snapshot do_refresh() {
  Snapshot s = make_base(ReqKind::Refresh);

  int level = 0;
  bool muted = false;
  s.volume_ok = volume::get_master_volume(level, muted);
  if (s.volume_ok) {
    s.volume = level;
    s.muted = muted;
  }

  // 逐屏亮度：DDC/CI 主路径 + WMI 回退，逐屏耗时，这也是本页必须走后台线程的原因。
  s.monitors = display::get_brightness();
  s.has_monitors = true;

  // 会话枚举也一并做掉：它比 DDC 读取便宜得多（毫秒级），而「刷新」按钮的用户预期是
  // 「这一页的数字都重新读一遍」—— 展开着软件音量列表时漏掉它，列表会一直停在旧数据上。
  fill_sessions(s);

  // 「读到空列表」不算失败（可能是远程桌面会话 / 未接显示器），由页面据实展示；
  // 只有音量和显示器都拿不到时才算整体失败。
  s.ok = s.volume_ok || !s.monitors.empty();
  if (!s.ok) s.error = "未检测到可用的音频或显示设备";
  return s;
}

// 只枚举会话，不碰 DDC/WMI（展开软件音量列表时调用，见 request_session_refresh）。
Snapshot do_refresh_sessions() {
  Snapshot s = make_base(ReqKind::RefreshSessions);
  fill_sessions(s);
  // 刻意恒置 ok：枚举失败（无音频端点 / COM 不可用）由 sessions_ok 表达，界面就地降级即可。
  // 这里若报错，落地层会为一次「刚展开列表」弹一条 Toast —— 那是打扰，不是提示。
  s.ok = true;
  return s;
}

// 只采集屏幕身份信息，不碰 DDC 读写、不枚举音频会话（展开屏幕信息块时调用）。
Snapshot do_refresh_monitors() {
  Snapshot s = make_base(ReqKind::RefreshMonitors);
  s.monitor_info = display::list_monitor_info();
  s.has_monitor_info = true;
  // 刻意恒置 ok：单个字段查不到（EDID 被 OSD 关掉、非 WMI 驱动、虚拟显示器、远程桌面
  // 会话）是常态，由界面把那几个字段显示成「未知」。这里若报错，落地层会为一次
  // 「刚展开信息块」弹一条 Toast —— 那是打扰，不是提示。
  s.ok = true;
  return s;
}

Snapshot do_set_volume(int level) {
  Snapshot s = make_base(ReqKind::SetVolume);
  s.ok = volume::set_master_volume(level);
  if (!s.ok) {
    s.error = "音量设置失败（无可用音频设备）";
    return s;
  }
  // 回读真值：WASAPI 会把目标值吸附到设备支持的步进，页面必须显示设备真实值，
  // 否则滑块会停在用户拖到的位置而实际音量是另一个数。
  int cur = 0;
  bool muted = false;
  s.volume_ok = volume::get_master_volume(cur, muted);
  if (s.volume_ok) {
    s.volume = cur;
    s.muted = muted;
  }
  return s;
}

Snapshot do_toggle_mute() {
  Snapshot s = make_base(ReqKind::ToggleMute);
  int cur = 0;
  bool muted = false;
  if (!volume::get_master_volume(cur, muted)) {
    s.error = "读取静音状态失败（无可用音频设备）";
    return s;
  }
  // 先读再显式写目标值，而不是用 volume::toggle_master_mute() 的返回值：
  // 那个返回值在「读到未静音」与「切换失败」两种情况下都是 false，无法区分。
  const bool target = !muted;
  s.ok = volume::set_master_mute(target);
  if (!s.ok) {
    s.error = "切换静音失败（无可用音频设备）";
    return s;
  }
  s.volume_ok = true;
  s.volume = cur;
  s.muted = target;
  return s;
}

Snapshot do_set_mute(bool muted) {
  Snapshot s = make_base(ReqKind::SetMute);
  s.ok = volume::set_master_mute(muted);
  if (!s.ok) {
    s.error = "设置静音状态失败（无可用音频设备）";
    return s;
  }
  int cur = 0;
  bool actual = muted;
  s.volume_ok = volume::get_master_volume(cur, actual);
  s.volume = cur;
  s.muted = actual;
  return s;
}

Snapshot do_set_brightness(int percent, int monitor_index) {
  Snapshot s = make_base(ReqKind::SetBrightness);
  // percent 是界面百分比（0~100）；display::set_brightness 也按百分比入参、
  // 内部再按各通道换算成设备档位。
  s.monitors = display::set_brightness(percent, monitor_index);
  s.has_monitors = true;
  // 单屏下发时 set_brightness 只返回被操作的那一块屏（见 display.h），必须告诉落地层
  // 「这是一份部分结果」：否则其余屏会从 UI 的逐屏列表里消失（面板少一条亮度行）。
  s.monitors_partial = monitor_index >= 0;
  if (s.monitors.empty()) {
    s.error = "未检测到显示器";
    return s;
  }
  s.ok = display::any_brightness_supported(s.monitors);
  if (!s.ok) s.error = "当前显示器不支持亮度调节（DDC/CI 与 WMI 均未响应）";
  return s;
}

// 闲置检测的活动探测：三层递进，任一层给出结论即短路。
Snapshot do_probe_activity(bool allow_powercfg) {
  Snapshot s = make_base(ReqKind::ProbeActivity);
  s.has_idle_probe = true;
  s.ok = true;  // 见 ReqKind::ProbeActivity 的说明：探不到第 3 层不是失败
  // 本字段的语义是「**未证明**第 3 层不可用」：只有真的起过 powercfg 并失败（下面
  // diag.ok 为假）才是结论。本次被节流挡掉第 3 层（allow_powercfg=false）**不是**结论 ——
  // 把「没试」当成「不可用」会让一次 120 秒窗口内的跳过永久关掉静音视频检测。
  s.idle_probe_powercfg_available = true;

  // 第 1 层：正在发声的音频会话（volume::list_sessions 只列 AudioSessionStateActive）。
  // 成本毫秒级，且能覆盖绝大多数「看视频 / 听歌」的场景。
  const std::vector<volume::SessionInfo> sessions = volume::list_sessions();
  if (!sessions.empty()) {
    s.idle_probe_active = true;
    s.idle_probe_reason = sessions.front().name + " 正在播放声音";
    return s;
  }

  // 第 2 层：系统忙 / 全屏独占 / 演示模式。手柄操作下的全屏游戏不会被键鼠时间戳看见，
  // 这一层是它的兜底。
  QUERY_USER_NOTIFICATION_STATE quns = QUNS_ACCEPTS_NOTIFICATIONS;
  if (SUCCEEDED(SHQueryUserNotificationState(&quns))) {
    if (quns == QUNS_RUNNING_D3D_FULL_SCREEN) {
      s.idle_probe_active = true;
      s.idle_probe_reason = "全屏程序正在运行";
      return s;
    }
    if (quns == QUNS_PRESENTATION_MODE) {
      s.idle_probe_active = true;
      s.idle_probe_reason = "系统处于演示模式";
      return s;
    }
    if (quns == QUNS_BUSY) {
      s.idle_probe_active = true;
      s.idle_probe_reason = "系统报告忙";
      return s;
    }
    if (quns == QUNS_NOT_PRESENT) {
      // 锁屏 / 屏保 / 非交互会话：没人看屏幕，既不算活动也不该动作。
      s.idle_probe_skip = true;
      return s;
    }
  }

  // 第 3 层：powercfg /requests 的 DISPLAY 段（静音看网页视频的唯一兜底）。
  // 需要管理员权限 —— 非提升运行时这里必然失败，如实上报「不可用」即可。
  if (!allow_powercfg) return s;
  const display::PowerDiagnose diag = display::diagnose_power();
  if (!diag.ok) {
    s.idle_probe_powercfg_available = false;
    return s;
  }
  if (idle_watch_math::display_section_has_requests(diag.requests)) {
    s.idle_probe_active = true;
    s.idle_probe_reason = "有程序持有显示器常亮请求（可能在播放视频）";
  }
  return s;
}

// 批量亮度写回：逐块屏走与 do_set_brightness 完全同一条通道（WMI 关联屏走 WMI、
// 其余走 DDC/CI 低层 VCP 0x10，读写同通道的既有约定不变）。
Snapshot do_restore_brightness(const std::vector<std::pair<int, int>>& levels) {
  Snapshot s = make_base(ReqKind::RestoreBrightness);
  s.has_monitors = true;
  s.monitors_partial = true;  // 只含被写回的屏：落地层按 index 合并，别整表替换
  for (const auto& entry : levels) {
    std::vector<display::MonitorBrightness> written =
        display::set_brightness(entry.second, entry.first);
    s.monitors.insert(s.monitors.end(), written.begin(), written.end());
  }
  // 与 do_set_brightness 同一个成功判据：display::set_brightness 对每个目标屏都会推一行
  // （不可调的屏也带 level = -1），所以「枚举到屏」不等于「真的写进去了」。
  s.ok = display::any_brightness_supported(s.monitors);
  if (!s.ok) s.error = "恢复亮度失败（未检测到可调节亮度的显示器，DDC/CI 与 WMI 均未响应）";
  return s;
}

Snapshot do_apply_automation(const AutomationApply& request) {
  Snapshot s = make_base(ReqKind::ApplyAutomation);
  bool ok = true;
  std::string error;

  if (request.volume >= 0) {
    const bool volume_ok = volume::set_master_volume(request.volume);
    ok = volume_ok && ok;
    if (!volume_ok && error.empty()) error = "联动音量设置失败（无可用音频设备）";
  }
  if (request.set_muted) {
    const bool mute_ok = volume::set_master_mute(request.muted);
    ok = mute_ok && ok;
    if (!mute_ok && error.empty()) error = "联动静音状态设置失败（无可用音频设备）";
  }

  if (request.brightness >= 0) {
    s.monitors = display::set_brightness(request.brightness, -1);
    s.has_monitors = true;
    const bool brightness_ok = display::any_brightness_supported(s.monitors);
    ok = brightness_ok && ok;
    if (!brightness_ok && error.empty()) error = "联动亮度设置失败（当前显示器不支持）";
  } else if (!request.restore_brightness.empty()) {
    s.has_monitors = true;
    s.monitors_partial = true;
    for (const auto& entry : request.restore_brightness) {
      const auto written = display::set_brightness(entry.second, entry.first);
      s.monitors.insert(s.monitors.end(), written.begin(), written.end());
    }
    const bool brightness_ok = display::any_brightness_supported(s.monitors);
    ok = brightness_ok && ok;
    if (!brightness_ok && error.empty()) error = "联动亮度恢复失败（当前显示器不支持）";
  }

  int cur = 0;
  bool muted = false;
  if (volume::get_master_volume(cur, muted)) {
    s.volume_ok = true;
    s.volume = cur;
    s.muted = muted;
  }
  s.ok = ok;
  if (!ok) s.error = error.empty() ? "联动设置失败" : error;
  return s;
}

Snapshot do_monitor_off() {
  Snapshot s = make_base(ReqKind::MonitorOff);
  s.ok = display::monitor_off();
  if (!s.ok) s.error = "息屏广播下发失败";
  return s;
}

Snapshot do_monitor_on() {
  Snapshot s = make_base(ReqKind::MonitorOn);
  s.ok = display::monitor_on();
  if (!s.ok) s.error = "点亮显示器广播下发失败";
  return s;
}

Snapshot do_diagnose() {
  Snapshot s = make_base(ReqKind::Diagnose);
  const auto diag = display::diagnose_power();
  s.has_diagnose = true;
  s.diagnose_ok = diag.ok;
  s.diagnose_requests = diag.requests;
  s.idle_ms = diag.idle_ms;
  s.ok = diag.ok;
  if (!diag.ok) s.error = "powercfg /requests 执行失败（无法读取待机阻止请求）";
  return s;
}

Snapshot do_wake_policy() {
  Snapshot s = make_base(ReqKind::WakePolicy);
  const wake_policy::Raw raw = wake_policy::parse_query(power::query_rtc_wake_setting());
  const wake_policy::Supply supply =
      wake_policy::supply_from_ac_line_status(power::ac_line_status());
  s.has_wake_policy = true;
  s.wake_advice = wake_policy::evaluate(raw, supply);
  s.ok = raw.ok;
  // 失败也说清楚：这一条读不到时页面会显示「未取到策略」，用户点按钮就能拿到自查命令，
  // 因此不需要在这里弹 Toast（见 window.cpp 的落地分支）。
  if (!raw.ok) s.error = "唤醒定时器策略读取失败（powercfg 无输出或输出无法解析）";
  return s;
}

// 逐会话写入的公共骨架：先按键定位并写入，成功后再回读这一条作为结果载荷。
// 回读是必要的：设备会把目标值吸附到自己的步进，界面必须显示真实值，否则滑块会停在
// 用户拖到的位置而实际音量是另一个数（与 do_set_volume 同一理由）。
Snapshot do_set_session(ReqKind kind, int arg, uint32_t pid, const std::string& session_id) {
  Snapshot s = make_base(kind);
  s.has_sessions = true;
  s.sessions_partial = true;  // 只含被操作的那一条，落地层按键合并而不是整表替换

  const bool written = kind == ReqKind::SetSessionVolume
                           ? volume::set_session_volume(pid, session_id, arg)
                           : volume::set_session_mute(pid, session_id, arg != 0);
  if (!written) {
    s.error = "该程序已停止播放声音，本次调整未生效";
    return s;
  }

  volume::SessionInfo info;
  if (volume::get_session(pid, session_id, info)) {
    s.sessions.push_back(std::move(info));
  }
  // 回读失败不算失败（会话刚好结束）：写已经生效，界面按下一次枚举刷新即可，
  // 这里报错只会让用户以为自己没调上。
  s.ok = true;
  return s;
}

Snapshot run_apply(ReqKind kind, int arg, int monitor_index, uint32_t pid,
                   const std::string& session_id, bool allow_powercfg,
                   const std::vector<std::pair<int, int>>& levels,
                   const AutomationApply& automation) {
  switch (kind) {
    case ReqKind::SetVolume: return do_set_volume(arg);
    case ReqKind::ToggleMute: return do_toggle_mute();
    case ReqKind::SetMute: return do_set_mute(arg != 0);
    case ReqKind::SetBrightness: return do_set_brightness(arg, monitor_index);
    case ReqKind::RestoreBrightness: return do_restore_brightness(levels);
    case ReqKind::ApplyAutomation: return do_apply_automation(automation);
    case ReqKind::ProbeActivity: return do_probe_activity(allow_powercfg);
    case ReqKind::MonitorOff: return do_monitor_off();
    case ReqKind::MonitorOn: return do_monitor_on();
    case ReqKind::Diagnose: return do_diagnose();
    case ReqKind::WakePolicy: return do_wake_policy();
    case ReqKind::SetSessionVolume:
    case ReqKind::SetSessionMute: return do_set_session(kind, arg, pid, session_id);
    case ReqKind::RefreshSessions: return do_refresh_sessions();
    // 刷新槽的种类理论上不会走到这里（只有 request_refresh / request_session_refresh /
    // request_monitor_info_refresh 会入队），但列出来才能让 switch 穷尽、不触发 C4062。
    case ReqKind::RefreshMonitors: return do_refresh_monitors();
    case ReqKind::Refresh: break;  // 刷新不走这个入口
  }
  return do_refresh();
}

// 刷新槽的三条执行路径。刻意收成一个具名函数而不是继续往 worker_main 的三元里塞分支：
// 刷新槽已经三种了，再加一个三元就把「这拍到底跑了什么」藏进了嵌套条件里。
Snapshot run_refresh(ReqKind kind) {
  if (kind == ReqKind::RefreshSessions) return do_refresh_sessions();
  if (kind == ReqKind::RefreshMonitors) return do_refresh_monitors();
  return do_refresh();
}

void worker_main() {
  for (;;) {
    ReqKind kind = ReqKind::Refresh;
    int arg = 0;
    int monitor_index = -1;
    uint32_t pid = 0;
    std::string session_id;
    bool allow_powercfg = true;
    std::vector<std::pair<int, int>> levels;
    AutomationApply automation;
    uint64_t seq = 0;
    bool is_apply = false;
    bool idle_tick = false;
    {
      std::unique_lock<std::mutex> lock(g_mutex);
      // 带超时的等待：超时（这一拍没有任何请求）就去做一次**默认播放设备**的检查，
      // 见 g_render_device_id 的说明。无超时的纯等待会让「换扬声器」这类外部变化永远
      // 没人发现 —— 它不产生任何请求。
      if (!g_cv.wait_for(lock, std::chrono::milliseconds(kDeviceWatchIntervalMs),
                         [] { return g_stop || g_has_apply || g_has_refresh; })) {
        idle_tick = true;
      }
      if (g_stop) return;
      if (!idle_tick) {
        if (g_has_apply) {
          g_has_apply = false;
          kind = g_apply.kind;
          arg = g_apply.arg;
          monitor_index = g_apply.monitor_index;
          pid = g_apply.pid;
          session_id = g_apply.session_id;  // 拷贝一份再出锁：g_apply 会被下一次入队覆盖
          allow_powercfg = g_apply.allow_powercfg;
          levels = g_apply.levels;  // 拷贝一份再出锁：g_apply 会被下一次入队覆盖
          automation = g_apply.automation;
          seq = g_apply.seq;
          is_apply = true;
        } else {
          g_has_refresh = false;
          kind = g_refresh_kind;
          seq = g_refresh_seq;
        }
      }
    }

    Snapshot snap;
    if (idle_tick) {
      // 只认「ID 变了」：读不到端点（设备正忙 / 刚拔掉）不算变化，否则会在设备不稳定的
      // 抖动期里反复回投，把页面刷成「一直正在读取」。
      const std::string id = volume::default_render_device_id();
      if (id.empty()) continue;
      bool changed = false;
      {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_render_device_id.empty()) {
          g_render_device_id = id;  // 首个基线：只记，不上报
        } else if (id != g_render_device_id) {
          g_render_device_id = id;
          changed = true;
        }
      }
      if (!changed) continue;
      snap = make_base(ReqKind::Refresh);
      snap.device_changed = true;
      snap.ok = true;
      // 换设备发生在既有请求之后，发一个新序号：结果落地层的「过期判定」因此仍然单调。
      std::lock_guard<std::mutex> lock(g_mutex);
      snap.seq = ++g_req_seq;
    } else {
      // 锁外执行系统调用：DDC/CI 可能阻塞数百毫秒，holding 锁会让 UI 的入队被卡住。
      snap = is_apply ? run_apply(kind, arg, monitor_index, pid, session_id, allow_powercfg, levels,
                                  automation)
                      : run_refresh(kind);
      snap.seq = seq;  // 回投产生它的请求序号（新鲜度判定的唯一依据）
    }

    HWND hwnd = nullptr;
    UINT msg = 0;
    {
      std::lock_guard<std::mutex> lock(g_mutex);
      g_result = std::move(snap);
      g_result_ready = true;
      hwnd = g_hwnd;
      msg = g_msg_result;
    }
    // 窗口可能已销毁（退出路径与 join 之间）：PostMessageW 失败即丢弃。
    if (hwnd && msg) PostMessageW(hwnd, msg, 0, 0);
  }
}

}  // namespace

void start(HWND hwnd, UINT msg_result) {
  std::lock_guard<std::mutex> lock(g_mutex);
  g_hwnd = hwnd;
  g_msg_result = msg_result;
  if (g_worker.joinable()) return;  // 已在运行：只更新回投目标
  g_stop = false;
  g_has_refresh = false;
  g_refresh_kind = ReqKind::Refresh;
  g_has_apply = false;
  g_result_ready = false;
  g_result = Snapshot{};
  g_worker = std::thread(worker_main);
}

void stop() {
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_worker.joinable()) return;
    g_stop = true;
  }
  g_cv.notify_all();
  // join 可能需要等到当前这次系统调用结束（DDC 单屏读/写最长数百毫秒），
  // 与 updater::stop_worker 的取舍一致：退出时宁可多等一会儿，也不能让线程
  // 活到 GDI+/COM 反初始化之后。
  g_worker.join();

  std::lock_guard<std::mutex> lock(g_mutex);
  g_stop = false;
  g_has_refresh = false;
  g_refresh_kind = ReqKind::Refresh;
  g_has_apply = false;
  g_result_ready = false;
  g_result = Snapshot{};
  g_hwnd = nullptr;
  g_msg_result = 0;
}

bool running() {
  std::lock_guard<std::mutex> lock(g_mutex);
  return g_worker.joinable();
}

uint64_t request_refresh() {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (!g_worker.joinable()) return 0;  // 未启动（离屏截图等路径）：静默忽略
  g_refresh_kind = ReqKind::Refresh;
  g_refresh_seq = ++g_req_seq;
  g_has_refresh = true;
  g_cv.notify_all();
  return g_refresh_seq;
}

uint64_t request_session_refresh() {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (!g_worker.joinable()) return 0;
  // 与全量刷新共用刷新槽：后到的覆盖先到的，因此「展开列表」紧跟一次「点刷新」只会做一次，
  // 反之亦然（最后一次入队的种类说了算，而它正是用户最近的意图）。
  g_refresh_kind = ReqKind::RefreshSessions;
  g_refresh_seq = ++g_req_seq;
  g_has_refresh = true;
  g_cv.notify_all();
  return g_refresh_seq;
}

uint64_t request_monitor_info_refresh() {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (!g_worker.joinable()) return 0;
  g_refresh_kind = ReqKind::RefreshMonitors;
  g_refresh_seq = ++g_req_seq;
  g_has_refresh = true;
  g_cv.notify_all();
  return g_refresh_seq;
}

uint64_t request_apply(ReqKind kind, int arg, int monitor_index) {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (!g_worker.joinable()) return 0;
  g_apply = ApplyRequest{};
  g_apply.kind = kind;
  g_apply.arg = arg;
  g_apply.monitor_index = monitor_index;
  g_apply.seq = ++g_req_seq;
  g_has_apply = true;
  g_cv.notify_all();
  return g_apply.seq;
}

uint64_t request_session_apply(ReqKind kind, int arg, uint32_t pid,
                               const std::string& session_id) {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (!g_worker.joinable()) return 0;
  g_apply = ApplyRequest{};
  g_apply.kind = kind;
  g_apply.arg = arg;
  g_apply.pid = pid;
  g_apply.session_id = session_id;
  g_apply.seq = ++g_req_seq;
  g_has_apply = true;
  g_cv.notify_all();
  return g_apply.seq;
}

uint64_t request_probe_activity(bool allow_powercfg) {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (!g_worker.joinable()) return 0;
  g_apply = ApplyRequest{};
  g_apply.kind = ReqKind::ProbeActivity;
  g_apply.allow_powercfg = allow_powercfg;
  g_apply.seq = ++g_req_seq;
  g_has_apply = true;
  g_cv.notify_all();
  return g_apply.seq;
}

uint64_t request_restore_brightness(const std::vector<std::pair<int, int>>& levels) {
  if (levels.empty()) return 0;  // 没有可写回的屏：不要白占一次槽位
  std::lock_guard<std::mutex> lock(g_mutex);
  if (!g_worker.joinable()) return 0;
  g_apply = ApplyRequest{};
  g_apply.kind = ReqKind::RestoreBrightness;
  g_apply.levels = levels;
  g_apply.seq = ++g_req_seq;
  g_has_apply = true;
  g_cv.notify_all();
  return g_apply.seq;
}

uint64_t request_automation_apply(const AutomationApply& request) {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (!g_worker.joinable()) return 0;
  g_apply = ApplyRequest{};
  g_apply.kind = ReqKind::ApplyAutomation;
  g_apply.automation = request;
  g_apply.seq = ++g_req_seq;
  g_has_apply = true;
  g_cv.notify_all();
  return g_apply.seq;
}

bool take(Snapshot& out) {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (!g_result_ready) return false;
  out = std::move(g_result);
  g_result = Snapshot{};
  g_result_ready = false;
  return true;
}

}  // namespace display_host
}  // namespace gui
