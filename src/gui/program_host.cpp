// 已授权软件托管实现。
#include "gui/program_host.h"
#include "gui/display_host.h"
#include "gui/leigod_host.h"
#include "sound_lock.h"

#include <algorithm>

#include "gui/ui_ids.h"
#include "config_store.h"
#include "power.h"

namespace gui::program_host {

namespace {

void request_automation_restore(UiState& st, const std::string& program_id) {
  const auto it = st.programs.automation_states.find(program_id);
  if (it == st.programs.automation_states.end() || !it->second.snapshot.valid) return;

  display_host::AutomationApply request;
  request.volume = it->second.snapshot.volume;
  request.set_muted = true;
  request.muted = it->second.snapshot.muted;
  for (const auto& monitor : it->second.snapshot.brightness) {
    if (monitor.index >= 0 && monitor.percent >= 0) {
      request.restore_brightness.emplace_back(monitor.index, monitor.percent);
    }
  }
  if (display_host::request_automation_apply(request) != 0) {
    sound_lock::set_enabled(it->second.snapshot.sound_lock);
    it->second.snapshot.valid = false;
  }
}

}  // namespace

void tick_automations(UiState& st) {
  std::vector<leigod_host::FallbackProfile> fallback_profiles;
  {
    std::lock_guard<std::recursive_mutex> lock(st.programs.mutex);
    for (const auto& profile : st.programs.store.profiles) {
      if (!profile.enabled || !profile.automation_enabled) continue;
      fallback_profiles.push_back({profile.executable_path, profile.arguments,
                                   profile.working_directory, profile.process_name,
                                   profile.automation_trigger, profile.automation_stop_leigod});
    }
  }
  leigod_host::set_fallback_profiles(std::move(fallback_profiles));

  std::lock_guard<std::recursive_mutex> lock(st.programs.mutex);
  const auto now = now_ms();
  for (const auto& profile : st.programs.store.profiles) {
    if (!profile.enabled || !profile.automation_enabled) continue;
    const bool alive = !st.programs.process_api.find_matching(profile).empty();
    auto& state = st.programs.automation_states[profile.id];
    program_automation::Snapshot current;
    current.volume = st.display.volume;
    current.muted = st.display.muted;
    current.sound_lock = sound_lock::enabled();
    for (const auto& monitor : st.display.monitors) {
      const int percent = display::brightness_percent(monitor);
      if (percent >= 0) {
        current.brightness.push_back({monitor.index, percent});
      }
    }
    const auto event = program_automation::tick(
        state, alive, now, static_cast<int64_t>(profile.automation_grace_sec) * 1000, current);
    if (event == program_automation::Event::Enter) {
      display_host::AutomationApply request;
      if (profile.automation_apply_volume) request.volume = profile.automation_volume;
      if (profile.automation_apply_brightness) request.brightness = profile.automation_brightness;
      display_host::request_automation_apply(request);
      if (profile.automation_apply_sound_lock) sound_lock::set_enabled(true);
    } else if (event == program_automation::Event::Restore && state.snapshot.valid) {
      display_host::AutomationApply request;
      request.volume = state.snapshot.volume;
      request.set_muted = true;
      request.muted = state.snapshot.muted;
      for (const auto& monitor : state.snapshot.brightness) {
        if (monitor.index >= 0 && monitor.percent >= 0) {
          request.restore_brightness.emplace_back(monitor.index, monitor.percent);
        }
      }
      display_host::request_automation_apply(request);
      sound_lock::set_enabled(state.snapshot.sound_lock);
      state.snapshot.valid = false;
    }
  }
}

namespace {

using program_store::ProgramProfile;
using program_store::Store;

// 锁内辅助：查找已启用的软件配置
ProgramProfile* find_authorized_program_unlocked(Store& store, const std::string& id) {
  for (auto& profile : store.profiles) {
    if (profile.id == id && profile.enabled) return &profile;
  }
  return nullptr;
}

// 停止结果 → 对外 mode 字符串。取值保持向后兼容（graceful / forced / none），
// 只新增 timed_out / aborted 两个真实态，避免把「没关掉」混进 graceful。
const char* stop_mode_name(program_control::StopMode mode) {
  switch (mode) {
    case program_control::StopMode::Graceful: return "graceful";
    case program_control::StopMode::Forced: return "forced";
    case program_control::StopMode::TimedOut: return "timed_out";
    case program_control::StopMode::Aborted: return "aborted";
    case program_control::StopMode::None: break;
  }
  return "none";
}

void refresh_profile_count(UiState& st) {
  std::lock_guard<std::recursive_mutex> lock(st.programs.mutex);
  st.programs.profile_count.store(
      static_cast<int>(st.programs.store.profiles.size()), std::memory_order_relaxed);
}

// 锁内：取「已启用的配置」快照；launches_out 非空时连托管实例一起拷贝
// （停止路径要靠它找到该软件的进程树）。锁只包住这一段，系统调用一律在锁外。
bool take_program_snapshot(UiState& st, const std::string& program_id, ProgramProfile& profile,
                           std::vector<program_store::ManagedLaunch>* launches_out) {
  std::lock_guard<std::recursive_mutex> lock(st.programs.mutex);
  auto* found = find_authorized_program_unlocked(st.programs.store, program_id);
  if (!found) return false;
  profile = *found;
  if (launches_out) *launches_out = st.programs.store.launches;
  return true;
}

// 锁内：登记一次成功启动。
void record_launch(UiState& st, const std::string& program_id,
                   const program_control::LaunchResult& launched) {
  std::lock_guard<std::recursive_mutex> lock(st.programs.mutex);
  st.programs.store.launches.push_back({program_id, launched.pid, now_ms(), launched.message});
}

// 锁内：删除已退出的托管实例记录。只在「确实关掉了」（优雅退出 / 已强制结束）时调用 ——
// 超时或中断时进程还在跑，删记录会让摘要报 0 个实例，还会让「运行中不可删除」的保护失效。
void erase_launches(UiState& st, const std::string& program_id,
                    const std::vector<DWORD>& pids) {
  std::lock_guard<std::recursive_mutex> lock(st.programs.mutex);
  auto& all = st.programs.store.launches;
  all.erase(std::remove_if(all.begin(), all.end(),
                           [&](const program_store::ManagedLaunch& launch) {
                             return launch.program_id == program_id &&
                                    std::find(pids.begin(), pids.end(), launch.root_pid) !=
                                        pids.end();
                           }),
            all.end());
}

// 停止结果 → 与同步接口一致的 JSON 回执。
nlohmann::json stop_result_json(const std::string& program_id,
                                const program_control::StopResult& stopped) {
  return {{"status", stopped.mode == program_control::StopMode::None ? "not_found" : "ok"},
          {"program_id", program_id},
          {"pids", stopped.target_pids},
          {"mode", stop_mode_name(stopped.mode)},
          {"message", stopped.message}};
}

// 停止结果落地。同步（云端指令 / 定时规则 / 电源动作前关闭）与异步（软件控制页）
// 两条路径共用，免得「页面点关闭」与「云端指令关闭」的记账方式各写一份而漂移。
void apply_stop_result(UiState& st, const std::string& program_id,
                       const program_control::StopResult& stopped, bool persist_now) {
  const bool closed = stopped.mode == program_control::StopMode::Graceful ||
                      stopped.mode == program_control::StopMode::Forced;
  if (closed) erase_launches(st, program_id, stopped.target_pids);
  if (persist_now && stopped.mode != program_control::StopMode::None) persist(st);
}

// 锁内：登记 / 解除一条在途异步请求（同程序的旧记录先顶掉，避免重复提交堆积）。
void push_pending(UiState& st, const std::string& program_id, bool is_start,
                  int64_t deadline_ms) {
  auto& ops = st.programs_page.pending_ops;
  ops.erase(std::remove_if(ops.begin(), ops.end(),
                           [&](const ProgramPendingOp& op) {
                             return op.program_id == program_id;
                           }),
            ops.end());
  ops.push_back({program_id, is_start, deadline_ms});
}

void clear_pending(UiState& st, const std::string& program_id) {
  auto& ops = st.programs_page.pending_ops;
  ops.erase(std::remove_if(ops.begin(), ops.end(),
                           [&](const ProgramPendingOp& op) {
                             return op.program_id == program_id;
                           }),
            ops.end());
}

}  // namespace

void init(UiState& st, const nlohmann::json& settings) {
  {
    std::lock_guard<std::recursive_mutex> lock(st.programs.mutex);
    st.programs.store = program_store::read_settings(settings);
    for (auto& schedule : st.programs.store.schedules) {
      if (schedule.enabled && schedule.next_run_at_ms <= 0) {
        schedule.next_run_at_ms = program_store::next_run_at_ms(
            schedule, now_ms(), power::local_offset_ms());
      }
    }
  }
  refresh_profile_count(st);
  // 角标计数在启动时也刷新一次：mark_schedules_changed 只在「有变更」时才被调用，
  // 而刚读进来的配置本身就可能是几条启用中的计划（不刷新角标就是 0，看起来像没有计划）。
  mark_schedules_changed(st);
}

int profile_count(const UiState& st) {
  return st.programs.profile_count.load(std::memory_order_relaxed);
}

nlohmann::json start_authorized_program(UiState& st, const std::string& program_id) {
  ProgramProfile profile;
  if (!take_program_snapshot(st, program_id, profile, nullptr)) {
    return {{"status", "program_not_authorized"}, {"program_id", program_id}};
  }

  // 锁外：elevate 时 ShellExecuteEx "runas" 可能弹 UAC 并长时间阻塞。
  // 软件控制页的按钮不走这里（走 request_start + program_runner 工作线程）；
  // 云端指令与定时规则仍是同步调用（本次修复刻意不扩大范围）。
  const auto launched = st.programs.process_api.launch(profile);
  if (!launched.ok) {
    return {{"status", "launch_failed"},
            {"program_id", program_id},
            {"message", launched.message}};
  }

  record_launch(st, program_id, launched);
  persist(st);
  return {{"status", "ok"},
          {"program_id", program_id},
          {"pids", {launched.pid}},
          {"message", launched.message}};
}

nlohmann::json stop_authorized_program(UiState& st, const std::string& program_id) {
  ProgramProfile profile;
  std::vector<program_store::ManagedLaunch> launches;
  if (!take_program_snapshot(st, program_id, profile, &launches)) {
    return {{"status", "program_not_authorized"}, {"program_id", program_id}};
  }

  // 锁外：program_control::stop 最多等待 graceful_close_timeout_sec（默认 30s）
  const auto stopped = program_control::stop(st.programs.process_api, profile, launches);
  apply_stop_result(st, program_id, stopped, /*persist_now=*/true);
  return stop_result_json(program_id, stopped);
}

// ── 软件控制页的异步启停 ──
// 只改「页面按钮」这一条链路：配置/实例快照在 UI 线程锁内取好，系统调用交给
// program_runner 工作线程，结果经 kMsgProgramResult 回投后由 apply_runner_result
// 落地并播报。窗口在此期间保持可交互（这正是本次修复的目标）。
AsyncAccept request_start(UiState& st, const std::string& program_id) {
  ProgramProfile profile;
  if (!take_program_snapshot(st, program_id, profile, nullptr)) return AsyncAccept::NotAuthorized;
  if (!program_runner::request_start(std::move(profile))) return AsyncAccept::RunnerUnavailable;
  // 不设兜底期限：提权启动要等用户点 UAC，任何上限都可能在用户还在看弹窗时误解除锁定。
  push_pending(st, program_id, /*is_start=*/true, 0);
  return AsyncAccept::Queued;
}

AsyncAccept request_stop(UiState& st, const std::string& program_id) {
  ProgramProfile profile;
  std::vector<program_store::ManagedLaunch> launches;
  if (!take_program_snapshot(st, program_id, profile, &launches)) {
    return AsyncAccept::NotAuthorized;
  }
  const int64_t timeout_ms = static_cast<int64_t>(profile.graceful_close_timeout_sec) * 1000;
  if (!program_runner::request_stop(std::move(profile), std::move(launches))) {
    return AsyncAccept::RunnerUnavailable;
  }
  // 兜底期限 = 关闭超时 + 15s 余量：正常一定由结果消息解除，这里只防「结果永不返回」
  // （工作线程异常 / 消息丢失）把按钮永久锁死。
  push_pending(st, program_id, /*is_start=*/false, now_ms() + timeout_ms + 15000);
  return AsyncAccept::Queued;
}

AsyncOutcome apply_runner_result(UiState& st, const program_runner::Result& result) {
  AsyncOutcome outcome;
  outcome.is_start = result.kind == program_runner::Kind::Start;
  outcome.program_id = result.program_id;
  clear_pending(st, result.program_id);

  if (outcome.is_start) {
    outcome.status = result.launch.ok ? "ok" : "launch_failed";
    outcome.message = result.launch.message;
    if (result.launch.ok) {
      record_launch(st, result.program_id, result.launch);
      persist(st);
    }
    return outcome;
  }

  outcome.mode = stop_mode_name(result.stop.mode);
  outcome.message = result.stop.message;
  outcome.status = result.stop.mode == program_control::StopMode::None ? "not_found" : "ok";
  apply_stop_result(st, result.program_id, result.stop, /*persist_now=*/true);
  return outcome;
}

int expire_pending(UiState& st) {
  const int64_t now = now_ms();
  auto& ops = st.programs_page.pending_ops;
  const size_t before = ops.size();
  ops.erase(std::remove_if(ops.begin(), ops.end(),
                           [&](const ProgramPendingOp& op) {
                             return op.deadline_ms > 0 && now >= op.deadline_ms;
                           }),
            ops.end());
  return static_cast<int>(before - ops.size());
}

nlohmann::json create_program_profile(UiState& st, program_store::ProgramProfile profile) {
  const auto validation = program_store::validate_profile(profile);
  if (!validation.ok) return {{"status", "invalid_profile"}, {"message", validation.message}};
  {
    std::lock_guard<std::recursive_mutex> lock(st.programs.mutex);
    const auto duplicate = std::find_if(
        st.programs.store.profiles.begin(), st.programs.store.profiles.end(),
        [&](const ProgramProfile& item) { return item.id == profile.id; });
    if (duplicate != st.programs.store.profiles.end()) {
      return {{"status", "already_exists"}, {"program_id", profile.id}};
    }
    if (profile.config_revision <= 0) profile.config_revision = 1;
    st.programs.store.profiles.push_back(std::move(profile));
  }
  refresh_profile_count(st);
  persist(st);
  return {{"status", "ok"}};
}

nlohmann::json update_program_profile(UiState& st, program_store::ProgramProfile profile) {
  const auto validation = program_store::validate_profile(profile);
  if (!validation.ok) return {{"status", "invalid_profile"}, {"message", validation.message}};
  {
    std::lock_guard<std::recursive_mutex> lock(st.programs.mutex);
    const auto it = std::find_if(
        st.programs.store.profiles.begin(), st.programs.store.profiles.end(),
        [&](const ProgramProfile& item) { return item.id == profile.id; });
    if (it == st.programs.store.profiles.end()) {
      return {{"status", "not_found"}, {"program_id", profile.id}};
    }
    if (it->automation_enabled && !profile.automation_enabled) {
      request_automation_restore(st, profile.id);
    }
    profile.config_revision = std::max(profile.config_revision, it->config_revision + 1);
    *it = std::move(profile);
  }
  persist(st);
  return {{"status", "ok"}};
}

nlohmann::json delete_program_profile(UiState& st, const std::string& program_id) {
  std::lock_guard<std::recursive_mutex> lock(st.programs.mutex);
  const auto running = std::find_if(
      st.programs.store.launches.begin(), st.programs.store.launches.end(),
      [&](const program_store::ManagedLaunch& launch) { return launch.program_id == program_id; });
  if (running != st.programs.store.launches.end()) {
    return {{"status", "program_running"}, {"program_id", program_id}};
  }
  request_automation_restore(st, program_id);
  const auto old_size = st.programs.store.profiles.size();
  st.programs.store.profiles.erase(
      std::remove_if(st.programs.store.profiles.begin(), st.programs.store.profiles.end(),
                     [&](const ProgramProfile& profile) { return profile.id == program_id; }),
      st.programs.store.profiles.end());
  if (st.programs.store.profiles.size() == old_size) {
    return {{"status", "not_found"}, {"program_id", program_id}};
  }
  st.programs.store.schedules.erase(
      std::remove_if(st.programs.store.schedules.begin(), st.programs.store.schedules.end(),
                     [&](const program_store::ProgramSchedule& schedule) {
                       return schedule.program_id == program_id;
                     }),
      st.programs.store.schedules.end());
  refresh_profile_count(st);
  persist(st);
  return {{"status", "ok"}, {"program_id", program_id}};
}

nlohmann::json toggle_program_profile(UiState& st, const std::string& program_id) {
  {
    std::lock_guard<std::recursive_mutex> lock(st.programs.mutex);
    const auto it = std::find_if(
        st.programs.store.profiles.begin(), st.programs.store.profiles.end(),
        [&](const ProgramProfile& profile) { return profile.id == program_id; });
    if (it == st.programs.store.profiles.end()) {
      return {{"status", "not_found"}, {"program_id", program_id}};
    }
    const bool next_enabled = !it->enabled;
    if (!next_enabled && it->automation_enabled) request_automation_restore(st, program_id);
    it->enabled = next_enabled;
  }
  persist(st);
  return {{"status", "ok"}, {"program_id", program_id}};
}

nlohmann::json close_before_power_action(UiState& st, PowerAction action) {
  std::vector<std::string> program_ids;
  {
    std::lock_guard<std::recursive_mutex> lock(st.programs.mutex);
    for (const auto& profile : st.programs.store.profiles) {
      const bool selected = action == PowerAction::Hibernate
                                ? profile.close_before_hibernate
                                : profile.close_before_sleep;
      if (profile.enabled && selected) program_ids.push_back(profile.id);
    }
  }

  int graceful = 0;
  int forced = 0;
  int failed = 0;
  for (const auto& program_id : program_ids) {
    const auto result = stop_authorized_program(st, program_id);
    const auto status = result.value("status", "error");
    const auto mode = result.value("mode", "none");
    if (status == "ok" && mode == "graceful") {
      ++graceful;
    } else if (status == "ok" && mode == "forced") {
      ++forced;
    } else {
      // 含 timed_out（超时且未允许强制关闭）与 aborted：进程仍在运行就是失败。
      // 注意这是 behavior change —— 从前超时被报成 graceful（假成功），
      // 因此进入电源动作前现在会如实提示「有软件未能关闭」。
      ++failed;
    }
  }
  return {{"status", failed == 0 ? "ok" : "completed_with_failures"},
          {"attempted", static_cast<int>(program_ids.size())},
          {"graceful", graceful},
          {"forced", forced},
          {"failed", failed}};
}

nlohmann::json add_program_schedule(UiState& st, const ScheduleInput& input) {
  program_store::ProgramSchedule schedule;
  schedule.id = input.schedule_id.empty()
                    ? "program-plan-" + std::to_string(now_ms())
                    : input.schedule_id;
  schedule.program_id = input.program_id;
  schedule.operation = input.operation;
  schedule.trigger = input.trigger;
  schedule.once_at_ms = input.once_at_ms;
  schedule.local_time = input.local_time;
  schedule.weekdays = input.weekdays;
  schedule.enabled = input.enabled;
  // 负数（远程报文越界值 / 手改配置）统一按「不限」：写下去会让递减逻辑把一个负数当
  // 「不限」用，而文件里一直躺着一个负数。
  schedule.repeat_remaining = input.repeat_remaining > 0 ? input.repeat_remaining : 0;
  schedule.label = input.label;
  schedule.next_run_at_ms = program_store::next_run_at_ms(
      schedule, now_ms(), power::local_offset_ms());
  // 排不出下一次到点（时刻非法 / 每周没勾星期 / 时刻已过去）一律拒绝：放过它就会留下一条
  // 「看着已启用、永远不会触发」的计划 —— 用户只会觉得计划功能坏了。
  if (schedule.next_run_at_ms <= now_ms()) {
    return {{"status", "invalid_schedule"}, {"message", "请输入有效的执行时间和星期"}};
  }
  // 回执要用 id，而下面会 move 掉 schedule —— move 之后成员是「有效但未指定」的值，
  // 读它就等于读一段随机内容（回执里的 schedule_id 会变成空串或乱码）。
  const std::string new_id = schedule.id;
  {
    std::lock_guard<std::recursive_mutex> lock(st.programs.mutex);
    if (find_authorized_program_unlocked(st.programs.store, schedule.program_id) == nullptr) {
      return {{"status", "program_not_authorized"}};
    }
    auto& all = st.programs.store.schedules;
    const auto existing = std::find_if(all.begin(), all.end(), [&](const auto& item) {
      return item.id == schedule.id;
    });
    if (existing == all.end()) {
      schedule.created_at_ms = now_ms();
      all.push_back(std::move(schedule));
    } else {
      // 覆盖同 id 的那条（远程改时间 / 本地改设置）：创建时间是**这条计划的身份**，
      // 执行历史同理，都不能被覆盖动作抹掉 —— 计划中心按创建时间列给人看的就是它。
      schedule.created_at_ms = existing->created_at_ms > 0 ? existing->created_at_ms : now_ms();
      schedule.last_run_at_ms = existing->last_run_at_ms;
      schedule.last_result = existing->last_result;
      *existing = std::move(schedule);
    }
  }
  mark_schedules_changed(st);
  persist(st);
  return {{"status", "ok"}, {"program_id", input.program_id}, {"schedule_id", new_id}};
}

nlohmann::json delete_program_schedule(UiState& st, const std::string& schedule_id) {
  {
    std::lock_guard<std::recursive_mutex> lock(st.programs.mutex);
    auto& schedules = st.programs.store.schedules;
    const auto old_size = schedules.size();
    schedules.erase(
        std::remove_if(schedules.begin(), schedules.end(),
                       [&](const program_store::ProgramSchedule& item) {
                         return item.id == schedule_id;
                       }),
        schedules.end());
    if (old_size == schedules.size()) return {{"status", "not_found"}};
  }
  mark_schedules_changed(st);
  persist(st);
  return {{"status", "ok"}};
}

uint64_t schedule_revision(const UiState& st) {
  return st.programs.schedule_revision.load(std::memory_order_relaxed);
}

void mark_schedules_changed(UiState& st) {
  st.programs.schedule_revision.fetch_add(1, std::memory_order_relaxed);
  // 顺带把「启用中的软件计划条数」重算一次（侧栏角标）。放在这里而不是让页面每帧加锁遍历：
  // 所有增删改路径都会经过本函数，而遍历本身要与云端线程抢同一把锁 —— 每帧抢一次纯属白做。
  // 本函数在锁外被调用（cloud_link 的 program_config_delete 是唯一在锁内调用的地方，
  // recursive_mutex 允许重入），因此这里自己加锁是安全的。
  std::lock_guard<std::recursive_mutex> lock(st.programs.mutex);
  int active = 0;
  for (const auto& schedule : st.programs.store.schedules) {
    if (schedule.enabled && schedule.next_run_at_ms > 0) ++active;
  }
  st.programs.active_schedule_count.store(active, std::memory_order_relaxed);
}

namespace {

// 定时规则命中的一次启停，返回与同步接口同一套 status（不落盘：整批结束后统一落盘一次）。
// 与云端指令路径一样保持同步执行 —— 本次修复只把「软件控制页按钮」搬到工作线程。
std::string run_scheduled_op(UiState& st, program_store::ProgramOperation op,
                             const std::string& program_id) {
  if (op == program_store::ProgramOperation::Start) {
    ProgramProfile profile;
    if (!take_program_snapshot(st, program_id, profile, nullptr)) {
      return "program_not_authorized";
    }
    const auto launched = st.programs.process_api.launch(profile);
    if (!launched.ok) return "launch_failed";
    record_launch(st, program_id, launched);
    return "ok";
  }

  ProgramProfile profile;
  std::vector<program_store::ManagedLaunch> launches;
  if (!take_program_snapshot(st, program_id, profile, &launches)) {
    return "program_not_authorized";
  }
  const auto stopped = program_control::stop(st.programs.process_api, profile, launches);
  apply_stop_result(st, program_id, stopped, /*persist_now=*/false);
  return stop_result_json(program_id, stopped).value("status", "error");
}

}  // namespace

void run_due_program_schedules(UiState& st) {
  const int64_t now = now_ms();

  // 1) 锁内收集到期条目（副本），随后在锁外执行启停
  struct DueItem {
    std::string schedule_id;
    program_store::ProgramOperation op;
    std::string program_id;
  };
  std::vector<DueItem> due;
  {
    std::lock_guard<std::recursive_mutex> lock(st.programs.mutex);
    for (const auto& schedule : st.programs.store.schedules) {
      if (!schedule.enabled || schedule.next_run_at_ms <= 0 ||
          schedule.next_run_at_ms > now) {
        continue;
      }
      due.push_back({schedule.id, schedule.operation, schedule.program_id});
    }
  }
  if (due.empty()) return;

  // 2) 锁外逐条执行（UAC / 优雅关闭期间不阻塞云端心跳）
  std::vector<std::pair<std::string, std::string>> results;  // schedule_id -> status
  results.reserve(due.size());
  for (const auto& item : due) {
    results.emplace_back(item.schedule_id, run_scheduled_op(st, item.op, item.program_id));
  }

  // 3) 锁内回写结果并推进调度
  bool changed = false;
  {
    std::lock_guard<std::recursive_mutex> lock(st.programs.mutex);
    for (auto& schedule : st.programs.store.schedules) {
      const auto it = std::find_if(results.begin(), results.end(),
                                   [&](const auto& r) { return r.first == schedule.id; });
      if (it == results.end()) continue;
      // 执行期间可能被云端指令改动：重新校验，避免用过期时间误触发
      if (!schedule.enabled || schedule.next_run_at_ms <= 0 ||
          schedule.next_run_at_ms > now) {
        continue;
      }
      schedule.last_run_at_ms = schedule.next_run_at_ms;
      schedule.last_result = it->second;
      // 3.14.0：一次性执行完即失效；带次数的重复计划递减，用尽（remaining == 1）同样失效 ——
      // 与电源计划那条链路的收链语义一致：最后一条照常执行，执行完不再续排。
      const int remaining = schedule.repeat_remaining;
      if (schedule.trigger == program_store::Trigger::Once || remaining == 1) {
        schedule.enabled = false;
      } else {
        if (remaining > 0) schedule.repeat_remaining = remaining - 1;
        schedule.next_run_at_ms =
            program_store::next_run_at_ms(schedule, now, power::local_offset_ms());
        // 兜底：排不出下一次（掩码被远程改空等）就失效，别留一条永远不合法的规则在列表里
        // 每拍被重新判定一次。
        if (schedule.next_run_at_ms <= now) schedule.enabled = false;
      }
      changed = true;
    }
  }
  if (changed) {
    mark_schedules_changed(st);
    persist(st);
  }
}

nlohmann::json program_control_summary(UiState& st) {
  // 锁内只拷贝纯数据，is_alive 系统调用在锁外逐个执行
  struct ProfileRow {
    std::string id, name;
    bool enabled = false;
    bool elevate = false;
    bool close_before_hibernate = false;
    bool close_before_sleep = false;
    int64_t config_revision = 0;
    std::vector<uint32_t> pids;
  };
  struct ScheduleRow {
    std::string id, program_id, last_result, local_time;
    program_store::ProgramOperation op = program_store::ProgramOperation::Start;
    program_store::Trigger trigger = program_store::Trigger::Once;
    int64_t once_at_ms = 0;
    int64_t next_run_at_ms = 0;
    uint8_t weekdays = 0;
    int repeat_remaining = 0;
    bool enabled = false;
  };

  std::vector<ProfileRow> profile_rows;
  std::vector<ScheduleRow> schedule_rows;
  {
    std::lock_guard<std::recursive_mutex> lock(st.programs.mutex);
    const Store& store = st.programs.store;
    profile_rows.reserve(store.profiles.size());
    for (const auto& profile : store.profiles) {
      ProfileRow row;
      row.id = profile.id;
      row.name = profile.name;
      row.enabled = profile.enabled;
      row.elevate = profile.elevate;
      row.close_before_hibernate = profile.close_before_hibernate;
      row.close_before_sleep = profile.close_before_sleep;
      row.config_revision = profile.config_revision;
      for (const auto& launch : store.launches) {
        if (launch.program_id == profile.id) row.pids.push_back(launch.root_pid);
      }
      profile_rows.push_back(std::move(row));
    }
    schedule_rows.reserve(store.schedules.size());
    for (const auto& schedule : store.schedules) {
      ScheduleRow row;
      row.id = schedule.id;
      row.program_id = schedule.program_id;
      row.last_result = schedule.last_result;
      row.op = schedule.operation;
      row.trigger = schedule.trigger;
      row.once_at_ms = schedule.once_at_ms;
      row.next_run_at_ms = schedule.next_run_at_ms;
      row.local_time = schedule.local_time;
      row.weekdays = schedule.weekdays;
      row.repeat_remaining = schedule.repeat_remaining;
      row.enabled = schedule.enabled;
      schedule_rows.push_back(std::move(row));
    }
  }

  nlohmann::json profiles = nlohmann::json::array();
  for (auto& row : profile_rows) {
    int managed_instances = 0;
    for (const DWORD pid : row.pids) {
      if (st.programs.process_api.is_alive(pid)) ++managed_instances;
    }
    profiles.push_back({{"id", row.id},
                        {"name", row.name},
                        {"enabled", row.enabled},
                        {"elevate", row.elevate},
                        {"closeBeforeHibernate", row.close_before_hibernate},
                        {"closeBeforeSleep", row.close_before_sleep},
                        {"configRevision", row.config_revision},
                        {"managedInstances", managed_instances}});
  }

  nlohmann::json schedules = nlohmann::json::array();
  for (const auto& row : schedule_rows) {
    const char* trigger = row.trigger == program_store::Trigger::Once      ? "once"
                          : row.trigger == program_store::Trigger::Daily    ? "daily"
                          : row.trigger == program_store::Trigger::Weekdays ? "weekdays"
                                                                            : "weekly";
    schedules.push_back(
        {{"id", row.id},
         {"programId", row.program_id},
         {"operation", row.op == program_store::ProgramOperation::Start ? "start" : "stop"},
         {"trigger", trigger},
         // 3.14.0 新增：与本地计划中心展示同一套字段（网页回显不用再自己猜语义）。
         {"onceAtMs", row.once_at_ms},
         {"localTime", row.local_time},
         {"weekdays", row.weekdays},
         {"repeatRemaining", row.repeat_remaining},
         {"nextRunAtMs", row.next_run_at_ms},
         {"enabled", row.enabled},
         {"lastResult", row.last_result}});
  }
  return {{"profiles", profiles}, {"schedules", schedules}};
}

void persist(UiState& st) {
  std::lock_guard<std::recursive_mutex> lock(st.programs.mutex);
  auto settings = config_store::load_settings();
  program_store::write_settings(settings, st.programs.store);
  config_store::save_settings(settings);
}

}  // namespace gui::program_host
