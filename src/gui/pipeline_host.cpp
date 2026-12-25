#include "gui/pipeline_host.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <exception>
#include <map>
#include <mutex>
#include <stop_token>
#include <thread>
#include "gui/automation_effects.h"

namespace gui::pipeline_host {
namespace {
using namespace automation_pipeline;
std::mutex g_mutex;
std::condition_variable g_cv;
bool g_started = false;
HWND g_hwnd = nullptr;
UINT g_msg = 0;
uint64_t g_run_id = 0;
ActivePipelines g_active;
std::map<std::string, std::jthread> g_workers;
std::deque<Result> g_results;
std::optional<std::vector<program_store::ProgramProfile>> g_profiles;
std::vector<program_store::ManagedLaunch> g_launches;
struct ProgramEffect {
  uint64_t id = 0;
  program_runner::Result result;
};
std::vector<ProgramEffect> g_pending_effects;
uint64_t g_next_effect_id = 0;
std::mutex g_program_effect_mutex;

// 在锁内投递无载荷消息，所有值对象留在队列里。窗口销毁时 PostMessage 失败也不泄漏。
void publish_unlocked(Result result) {
  g_results.push_back(std::move(result));
  if (g_hwnd && g_msg) PostMessageW(g_hwnd, g_msg, 0, 0);
}

void publish(Result result) {
  std::lock_guard<std::mutex> lock(g_mutex);
  publish_unlocked(std::move(result));
}

void merge_launches(std::vector<program_store::ManagedLaunch>& target,
                    const std::vector<program_store::ManagedLaunch>& source) {
  for (const auto& launch : source) {
    const auto found = std::find_if(target.begin(), target.end(), [&](const auto& existing) {
      return existing.program_id == launch.program_id && existing.root_pid == launch.root_pid;
    });
    if (found == target.end()) target.push_back(launch);
  }
}

void apply_program_effect(std::vector<program_store::ManagedLaunch>& launches,
                          const program_runner::Result& result) {
  if (result.kind == program_runner::Kind::Start) {
    if (result.launch.ok) {
      merge_launches(launches, {{result.program_id, result.launch.pid, 0, result.launch.message}});
    }
    return;
  }
  if (result.stop.mode != program_control::StopMode::Graceful &&
      result.stop.mode != program_control::StopMode::Forced) return;
  launches.erase(std::remove_if(launches.begin(), launches.end(), [&](const auto& launch) {
    return launch.program_id == result.program_id &&
           std::find(result.stop.target_pids.begin(), result.stop.target_pids.end(), launch.root_pid) !=
               result.stop.target_pids.end();
  }), launches.end());
}

uint64_t remember_program_effect(const program_runner::Result& result) {
  std::lock_guard<std::mutex> lock(g_mutex);
  const uint64_t id = ++g_next_effect_id;
  g_pending_effects.push_back({id, result});
  return id;
}

void refresh_programs(program_store::Store& programs) {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (g_profiles) programs.profiles = *g_profiles;
  programs.launches = g_launches;
  for (const auto& effect : g_pending_effects) apply_program_effect(programs.launches, effect.result);
}

NodeOutcome execute_program(const Node& node, program_store::Store& programs,
                            program_runner::Result& result, const std::atomic<bool>& abort) {
  if (abort.load()) return {false, "执行已中断"};
  refresh_programs(programs);
  const auto profile = std::find_if(programs.profiles.begin(), programs.profiles.end(),
                                   [&](const auto& p) { return p.id == node.program_id && p.enabled; });
  if (profile == programs.profiles.end()) return {false, "软件配置已停用或不存在"};
  program_control::WindowsProcessApi api;
  result.program_id = node.program_id;
  if (node.kind == NodeKind::StartProgram) {
    result.kind = program_runner::Kind::Start;
    result.launch = api.launch(*profile);
    return {result.launch.ok, result.launch.message};
  }
  result.kind = program_runner::Kind::Stop;
  result.stop = program_control::stop(api, *profile, programs.launches, &abort);
  const bool closed = result.stop.mode == program_control::StopMode::Graceful ||
                      result.stop.mode == program_control::StopMode::Forced;
  return {closed, result.stop.message};
}

void worker(std::stop_token stop_token, Pipeline pipeline, program_store::Store programs,
            LeigodAdapter leigod, uint64_t run_id) {
  // program_control / automation_effects / 雷神适配器仍以 atomic<bool> 为中断接口。
  // stop_callback 把 jthread 的 stop_token 桥接成本次执行自己的中断标志：每条流水线
  // 各有一份，stop() 对任一 worker 的 request_stop 只中止它自己。
  std::atomic<bool> abort{false};
  std::stop_callback on_stop(stop_token, [&abort] {
    abort.store(true, std::memory_order_relaxed);
  });
  automation_effects::Snapshot snapshot;
  const auto outcome = execute_nodes(pipeline, [&abort] { return abort.load(); }, [&](const Node& node) {
    publish({EventKind::NodeStarted, pipeline.id, run_id, {RunStatus::Running, node.id, ""}, {}, false});
    NodeOutcome node_outcome;
    std::optional<program_runner::Result> program;
    uint64_t program_effect_id = 0;
    const bool system = automation_effects::is_system_node(node.kind);
    std::unique_lock<std::mutex> program_turn(g_program_effect_mutex, std::defer_lock);
    try {
      if (node.kind == NodeKind::Delay) {
        std::unique_lock<std::mutex> lock(g_mutex);
        const bool interrupted = g_cv.wait_for(lock, std::chrono::milliseconds(node.value),
                                               [&abort] { return abort.load(); });
        node_outcome = {!interrupted, interrupted ? "执行已中断" : ""};
      } else if (system) {
        node_outcome = automation_effects::execute(node, snapshot, abort);
      } else if (node.kind == NodeKind::StartProgram || node.kind == NodeKind::StopProgram) {
        program_turn.lock();
        if (abort.load()) node_outcome = {false, "执行已中断"};
        else {
          program.emplace();
          node_outcome = execute_program(node, programs, *program, abort);
        }
      } else {
        refresh_programs(programs);
        node_outcome = leigod ? leigod(node, programs, program, abort) : NodeOutcome{false, "雷神适配器未配置"};
      }
    } catch (const std::exception& ex) {
      node_outcome = {false, ex.what()};
    } catch (...) {
      node_outcome = {false, "节点执行异常"};
    }
    const auto status = abort.load() ? RunStatus::Cancelled :
        (node_outcome.ok ? RunStatus::Succeeded : RunStatus::Failed);
    if (program && !program->program_id.empty()) program_effect_id = remember_program_effect(*program);
    publish({EventKind::NodeFinished, pipeline.id, run_id, {status, node.id, node_outcome.message},
              std::move(program), system, program_effect_id});
    return node_outcome;
  });
  std::lock_guard<std::mutex> lock(g_mutex);
  g_active.finish(pipeline.id);
  publish_unlocked({EventKind::Finished, pipeline.id, run_id, outcome, {}, false});
}
}  // namespace

void start(HWND hwnd, UINT msg_result) {
  std::lock_guard<std::mutex> lock(g_mutex);
  g_hwnd = hwnd;
  g_msg = msg_result;
  g_started = true;
}

void stop() {
  std::map<std::string, std::jthread> workers;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_started = false;
    workers.swap(g_workers);
  }
  // request_stop 同步触发每个 worker 的 stop_callback（把各自的 abort 置位），
  // 再唤醒条件变量，等待在 Delay 节点上的线程会立即醒来。
  for (auto& entry : workers) entry.second.request_stop();
  g_cv.notify_all();
  for (auto& entry : workers) entry.second.join();
  std::lock_guard<std::mutex> lock(g_mutex);
  g_profiles.reset();
  g_launches.clear();
  g_hwnd = nullptr;
  g_msg = 0;
}

bool running(const std::string& pipeline_id) {
  std::lock_guard<std::mutex> lock(g_mutex);
  return g_active.running(pipeline_id);
}

TriggerResult trigger(Pipeline pipeline, program_store::Store programs, LeigodAdapter leigod) {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (!g_started) return {Accept::Unavailable, "流水线执行器未启动"};
  if (g_active.running(pipeline.id)) return {Accept::AlreadyRunning, "流水线正在执行"};
  if (!pipeline.enabled) return {Accept::Disabled, "流水线已停用"};
  std::vector<std::string> ids;
  for (const auto& profile : programs.profiles) if (profile.enabled) ids.push_back(profile.id);
  const auto validation = validate(pipeline, ids);
  if (!validation.ok || !pipeline.migration_error.empty()) {
    return {Accept::Invalid, validation.ok ? pipeline.migration_error : validation.message};
  }
  // UI 提交的快照是托管实例权威基线，未消费的节点变更由有序队列覆盖。
  g_launches = programs.launches;
  // 已完成线程发布最终结果后不会再获取 g_mutex，可在这里回收，避免长期累积线程句柄。
  for (auto it = g_workers.begin(); it != g_workers.end();) {
    if (!g_active.running(it->first)) {
      it->second.join();
      it = g_workers.erase(it);
    } else ++it;
  }
  const std::string id = pipeline.id;
  const auto run_id = ++g_run_id;
  g_active.try_start(id);
  try {
    auto inserted = g_workers.try_emplace(id);
    inserted.first->second = std::jthread(worker, std::move(pipeline), std::move(programs),
                                          std::move(leigod), run_id);
  } catch (const std::exception& ex) {
    g_workers.erase(id);
    g_active.finish(id);
    return {Accept::Unavailable, ex.what()};
  }
  return {Accept::Queued, "", run_id};
}

bool take(Result& out) {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (g_results.empty()) return false;
  out = std::move(g_results.front());
  g_results.pop_front();
  return true;
}

void sync_program_store(const program_store::Store& programs) {
  std::lock_guard<std::mutex> lock(g_mutex);
  g_profiles = programs.profiles;
  g_launches = programs.launches;
}

void acknowledge_program_effect(uint64_t effect_id) {
  if (!effect_id) return;
  std::lock_guard<std::mutex> lock(g_mutex);
  g_pending_effects.erase(std::remove_if(g_pending_effects.begin(), g_pending_effects.end(),
      [&](const auto& effect) { return effect.id == effect_id; }), g_pending_effects.end());
}
}  // namespace gui::pipeline_host
