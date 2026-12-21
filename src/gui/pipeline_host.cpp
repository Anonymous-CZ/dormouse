#include "gui/pipeline_host.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <exception>
#include <map>
#include <mutex>
#include <thread>
#include "gui/automation_effects.h"

namespace gui::pipeline_host {
namespace {
using namespace automation_pipeline;
std::mutex g_mutex;
std::condition_variable g_cv;
bool g_started = false;
std::atomic<bool> g_abort{false};
HWND g_hwnd = nullptr;
UINT g_msg = 0;
uint64_t g_run_id = 0;
ActivePipelines g_active;
std::map<std::string, std::thread> g_workers;
std::deque<Result> g_results;

// 在锁内投递无载荷消息，所有值对象留在队列里。窗口销毁时 PostMessage 失败也不泄漏。
void publish_unlocked(Result result) {
  g_results.push_back(std::move(result));
  if (g_hwnd && g_msg) PostMessageW(g_hwnd, g_msg, 0, 0);
}

void publish(Result result) {
  std::lock_guard<std::mutex> lock(g_mutex);
  publish_unlocked(std::move(result));
}

NodeOutcome execute_program(const Node& node, program_store::Store& programs,
                            program_runner::Result& result) {
  const auto profile = std::find_if(programs.profiles.begin(), programs.profiles.end(),
                                   [&](const auto& p) { return p.id == node.program_id && p.enabled; });
  if (profile == programs.profiles.end()) return {false, "软件配置已停用或不存在"};
  program_control::WindowsProcessApi api;
  result.program_id = node.program_id;
  if (node.kind == NodeKind::StartProgram) {
    result.kind = program_runner::Kind::Start;
    result.launch = api.launch(*profile);
    if (result.launch.ok) {
      programs.launches.push_back({node.program_id, result.launch.pid, 0, result.launch.message});
    }
    return {result.launch.ok, result.launch.message};
  }
  result.kind = program_runner::Kind::Stop;
  result.stop = program_control::stop(api, *profile, programs.launches, &g_abort);
  const bool closed = result.stop.mode == program_control::StopMode::Graceful ||
                      result.stop.mode == program_control::StopMode::Forced;
  if (closed) {
    auto& launches = programs.launches;
    launches.erase(std::remove_if(launches.begin(), launches.end(), [&](const auto& launch) {
      return launch.program_id == node.program_id &&
             std::find(result.stop.target_pids.begin(), result.stop.target_pids.end(), launch.root_pid) !=
                 result.stop.target_pids.end();
    }), launches.end());
  }
  return {closed, result.stop.message};
}

void worker(Pipeline pipeline, program_store::Store programs, LeigodAdapter leigod, uint64_t run_id) {
  automation_effects::Snapshot snapshot;
  const auto outcome = execute_nodes(pipeline, [] { return g_abort.load(); }, [&](const Node& node) {
    publish({EventKind::NodeStarted, pipeline.id, run_id, {RunStatus::Succeeded, node.id, ""}, {}, false});
    NodeOutcome node_outcome;
    std::optional<program_runner::Result> program;
    const bool system = automation_effects::is_system_node(node.kind);
    try {
      if (node.kind == NodeKind::Delay) {
        std::unique_lock<std::mutex> lock(g_mutex);
        const bool interrupted = g_cv.wait_for(lock, std::chrono::milliseconds(node.value),
                                               [] { return g_abort.load(); });
        node_outcome = {!interrupted, interrupted ? "执行已中断" : ""};
      } else if (system) {
        node_outcome = automation_effects::execute(node, snapshot, g_abort);
      } else if (node.kind == NodeKind::StartProgram || node.kind == NodeKind::StopProgram) {
        if (g_abort.load()) node_outcome = {false, "执行已中断"};
        else {
          program.emplace();
          node_outcome = execute_program(node, programs, *program);
        }
      } else {
        node_outcome = leigod ? leigod(node, g_abort) : NodeOutcome{false, "雷神适配器未配置（unsupported adapter）"};
      }
    } catch (const std::exception& ex) {
      node_outcome = {false, ex.what()};
    } catch (...) {
      node_outcome = {false, "节点执行异常"};
    }
    const auto status = g_abort.load() ? RunStatus::Cancelled :
        (node_outcome.ok ? RunStatus::Succeeded : RunStatus::Failed);
    publish({EventKind::NodeFinished, pipeline.id, run_id, {status, node.id, node_outcome.message},
             std::move(program), system});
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
  g_abort.store(false);
}

void stop() {
  std::map<std::string, std::thread> workers;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_started = false;
    g_abort.store(true);
    workers.swap(g_workers);
  }
  g_cv.notify_all();
  for (auto& entry : workers) entry.second.join();
  std::lock_guard<std::mutex> lock(g_mutex);
  g_results.clear();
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
    inserted.first->second = std::thread(worker, std::move(pipeline), std::move(programs),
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
}  // namespace gui::pipeline_host
