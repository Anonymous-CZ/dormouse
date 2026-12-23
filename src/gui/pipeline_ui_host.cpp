// 流水线 UI 线程入口实现（配置、边沿触发、结果落地）。线程模型见 pipeline_host.h。
#include "gui/pipeline_ui_host.h"

#include <algorithm>
#include <set>

#include "config_store.h"
#include "gui/debug_log.h"
#include "gui/leigod_host.h"
#include "gui/program_host.h"
#include "gui/process_probe.h"
#include "gui/ui_state.h"

namespace gui::pipeline_host {
namespace {

using ProcessObservation = process_probe::Observation;
int64_t g_next_probe_ms = 0;
// 一秒一轮，与后台 UI 心跳对齐；退出边沿仍保留 5 秒防抖。
// 每轮所有目标共享一次进程快照，并复用工作线程，收益不依赖 UI 前后台心跳频率。
constexpr int kProcessProbeIntervalMs = 1000;

std::vector<ProcessObservation> sample_processes(
    const std::vector<program_store::ProgramProfile>& profiles) {
  std::vector<ProcessObservation> observations;
  program_control::WindowsProcessApi api;
  const auto alive = api.observe_processes(profiles);
  if (!alive) return observations;
  observations.reserve(profiles.size());
  for (std::size_t i = 0; i < profiles.size(); ++i) {
    const auto& profile = profiles[i];
    observations.push_back({profile.id, profile.config_revision,
                            (*alive)[i]});
  }
  return observations;
}
process_probe::Worker g_samples(sample_processes);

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
  const bool enabled = std::any_of(st.pipelines.store.pipelines.begin(),
                                  st.pipelines.store.pipelines.end(), [](const auto& pipeline) {
    return pipeline.enabled && (pipeline.trigger.kind == automation_pipeline::TriggerKind::ProcessStart ||
                                pipeline.trigger.kind == automation_pipeline::TriggerKind::ProcessExit);
  });
  if (!enabled) {
    st.pipelines.process_samples.clear();
    stop_process_probe();
    return;
  }
  std::vector<ProcessObservation> observations;
  g_samples.take(observations);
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
  if (targets.empty()) {
    stop_process_probe();
  } else if (now >= g_next_probe_ms) {
    std::vector<program_store::ProgramProfile> profiles;
    for (const auto& profile : programs.profiles) {
      if (targets.count(profile.id)) profiles.push_back(profile);
    }
    try {
      if (g_samples.submit(std::move(profiles))) g_next_probe_ms = now + kProcessProbeIntervalMs;
    } catch (...) { /* 下一个心跳重试。 */ }
  }
}

void stop_process_probe() {
  g_samples.stop();
  g_next_probe_ms = 0;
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
