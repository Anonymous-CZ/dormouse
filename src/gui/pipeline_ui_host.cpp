// 流水线 UI 线程入口实现（配置、边沿触发、结果落地）。线程模型见 pipeline_host.h。
#include "gui/pipeline_ui_host.h"

#include <algorithm>
#include <chrono>
#include <future>
#include <set>

#include "config_store.h"
#include "gui/debug_log.h"
#include "gui/leigod_host.h"
#include "gui/program_host.h"
#include "gui/ui_state.h"

namespace gui::pipeline_host {
namespace {

struct ProcessObservation {
  std::string program_id;
  int64_t config_revision = 0;
  bool alive = false;
};
std::future<std::vector<ProcessObservation>> g_samples;
int64_t g_next_probe_ms = 0;
// 进程边沿探测周期（3.40.10）：原 500ms 一轮，每轮还要 std::async 起一个线程做全量进程
// 快照；退出边沿本身另有 5 秒防抖（observe_process_sample 的 grace_ms=5000），1 秒轮询
// 不会改变「短暂消失不算退出」的语义，却能把常驻 CPU 减半。
constexpr int kProcessProbeIntervalMs = 1000;

std::vector<ProcessObservation> sample_processes(std::vector<program_store::ProgramProfile> profiles) {
  std::vector<ProcessObservation> observations;
  program_control::WindowsProcessApi api;
  for (const auto& profile : profiles) {
    observations.push_back({profile.id, profile.config_revision,
                            !api.find_processes(profile).empty()});
  }
  return observations;
}

void note_trigger_result(UiState& st, const std::string& id, const TriggerResult& result) {
  auto& summary = st.pipelines.runs[id];
  if (result.accept == Accept::Queued) {
    summary.run_id = result.run_id;
    summary.status = "running";
    summary.node_id.clear();
    summary.message = "执行中";
  } else if (result.accept == Accept::AlreadyRunning) {
    summary.message = "执行中，已忽略重复触发";
  } else {
    summary.status = "failed";
    summary.message = result.message;
  }
  debug_log::append(L"pipelines.log", "pipeline=" + id + " trigger=" +
      std::to_string(static_cast<int>(result.accept)) + " " + result.message);
}

program_store::Store snapshot_programs(UiState& st) {
  std::lock_guard<std::recursive_mutex> lock(st.programs.mutex);
  return st.programs.store;
}

bool trigger_one(UiState& st, const automation_pipeline::Pipeline& pipeline) {
  const auto programs = snapshot_programs(st);
  const TriggerResult result = trigger(pipeline, programs,
      leigod_host::make_adapter(pipeline.trigger.program_id));
  note_trigger_result(st, pipeline.id, result);
  return result.accept == Accept::Queued;
}

}  // namespace

void init(UiState& st, const nlohmann::json& settings) {
  bool has_pipeline_list = false;
  if (settings.is_object()) {
    const auto pc = settings.find("programControl");
    if (pc != settings.end() && pc->is_object() && pc->contains("pipelines")) {
      has_pipeline_list = true;
    }
  }
  st.pipelines.store = automation_pipeline::read_settings(settings);
  sync_program_store(snapshot_programs(st));
  if (!has_pipeline_list && st.pipelines.store.pipelines.empty()) return;

  // 老的固定联动字段只在读入的一刻转成流水线。必须同时把旧 automationEnabled
  // 从内存态里关掉，避免旧字段与迁移出的流水线同时存在。
  bool changed = !has_pipeline_list;
  {
    std::lock_guard<std::recursive_mutex> lock(st.programs.mutex);
    for (auto& profile : st.programs.store.profiles) {
      if (profile.automation_enabled) {
        profile.automation_enabled = false;
        changed = true;
      }
    }
  }
  if (!changed) return;
  // 同一次写入保存迁移结果和旧字段的关闭状态，避免中途退出丢失旧配置。
  auto merged = settings;
  program_store::write_settings(merged, snapshot_programs(st));
  automation_pipeline::write_settings(merged, st.pipelines.store);
  config_store::save_settings(merged);
}

bool persist(UiState& st) {
  auto settings = config_store::load_settings();
  automation_pipeline::write_settings(settings, st.pipelines.store);
  return config_store::save_settings(settings);
}

void apply_result(UiState& st, const Result& result) {
  debug_log::append(L"pipelines.log", "pipeline=" + result.pipeline_id +
      " run=" + std::to_string(result.run_id) + " node=" + result.outcome.node_id +
      " event=" + std::to_string(static_cast<int>(result.kind)) +
      " status=" + std::to_string(static_cast<int>(result.outcome.status)) +
      " " + result.outcome.message);
  // 软件启动/关闭的记账不能随 UI 摘要被覆盖而丢失。
  if (result.program) {
    (void)program_host::apply_pipeline_result(st, *result.program);
    acknowledge_program_effect(result.program_effect_id);
  }
  auto& summary = st.pipelines.runs[result.pipeline_id];
  if (summary.run_id != result.run_id) return;
  if (result.kind == EventKind::NodeStarted) {
    summary.status = "running";
    summary.node_id = result.outcome.node_id;
    summary.message = "正在执行节点";
  } else if (result.kind == EventKind::NodeFinished) {
    summary.node_id = result.outcome.node_id;
    summary.message = result.outcome.message;
    if (result.outcome.status == automation_pipeline::RunStatus::Failed) summary.status = "failed";
  } else {
    switch (result.outcome.status) {
      case automation_pipeline::RunStatus::Succeeded: summary.status = "succeeded"; break;
      case automation_pipeline::RunStatus::Failed: summary.status = "failed"; break;
      case automation_pipeline::RunStatus::Cancelled: summary.status = "cancelled"; break;
      case automation_pipeline::RunStatus::Running: summary.status = "running"; break;
    }
    summary.message = result.outcome.message;
    if (!result.outcome.node_id.empty()) summary.node_id = result.outcome.node_id;
  }
}

void tick(UiState& st) {
  std::vector<ProcessObservation> observations;
  if (g_samples.valid() && g_samples.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready) {
    try { observations = g_samples.get(); } catch (...) { /* 本次探测失败，保留上一拍状态。 */ }
  }
  const int64_t now = static_cast<int64_t>(GetTickCount64());
  const auto programs = snapshot_programs(st);
  std::set<std::string> targets;
  for (auto& pipeline : st.pipelines.store.pipelines) {
    if (!pipeline.enabled) {
      st.pipelines.process_samples.erase(pipeline.id);
      continue;
    }
    const auto kind = pipeline.trigger.kind;
    if (kind != automation_pipeline::TriggerKind::ProcessStart &&
        kind != automation_pipeline::TriggerKind::ProcessExit) {
      continue;
    }
    const auto profile = std::find_if(programs.profiles.begin(), programs.profiles.end(),
      [&](const auto& p) { return p.id == pipeline.trigger.program_id && p.enabled; });
    if (profile == programs.profiles.end()) {
      st.pipelines.process_samples.erase(pipeline.id);
      continue;
    }
    targets.insert(profile->id);
    const auto observed = std::find_if(observations.begin(), observations.end(), [&](const auto& item) {
      return item.program_id == profile->id && item.config_revision == profile->config_revision;
    });
    if (observed == observations.end()) continue;
    auto& sample = st.pipelines.process_samples[pipeline.id];
    if (automation_pipeline::observe_process_sample(sample, pipeline.trigger, observed->alive, now, 5000)) {
      trigger_one(st, pipeline);
    }
  }
  if (!g_samples.valid() && !targets.empty() && now >= g_next_probe_ms) {
    std::vector<program_store::ProgramProfile> profiles;
    for (const auto& profile : programs.profiles) {
      if (targets.count(profile.id)) profiles.push_back(profile);
    }
    g_next_probe_ms = now + kProcessProbeIntervalMs;
    try {
      g_samples = std::async(std::launch::async, sample_processes, std::move(profiles));
    } catch (...) { /* 下一个心跳重试。 */ }
  }
}

TriggerResult trigger_pipeline(UiState& st, const std::string& pipeline_id) {
  const auto it = std::find_if(st.pipelines.store.pipelines.begin(),
                               st.pipelines.store.pipelines.end(),
                               [&](const auto& p) { return p.id == pipeline_id; });
  if (it == st.pipelines.store.pipelines.end()) {
    return {Accept::Invalid, "找不到这条流水线", 0};
  }
  if (running(pipeline_id)) {
    TriggerResult result{Accept::AlreadyRunning, "流水线正在执行", 0};
    note_trigger_result(st, pipeline_id, result);
    return result;
  }
  auto programs = snapshot_programs(st);
  TriggerResult result = trigger(*it, programs,
      leigod_host::make_adapter(it->trigger.program_id));
  note_trigger_result(st, pipeline_id, result);
  return result;
}

}  // namespace gui::pipeline_host
