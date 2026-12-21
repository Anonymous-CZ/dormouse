#pragma once

#include <string>
#include <set>
#include <vector>

namespace automation_pipeline {

enum class TriggerKind { Manual, ProcessStart, ProcessExit, LeigodSuccess, Unknown };
enum class NodeKind {
  Delay,
  StartProgram,
  StopProgram,
  SetVolume,
  SetBrightness,
  SoundLock,
  SoundLockLimit,
  RestoreSnapshot,
  StartGame,
  WaitGameExit,
  StopLeigod,
  Unknown
};

struct Trigger {
  TriggerKind kind = TriggerKind::Manual;
  std::string program_id;
  bool fire_if_already_running = false;
};

struct Node {
  std::string id;
  NodeKind kind = NodeKind::Delay;
  int value = 0;
  std::string program_id;
  bool enabled = true;
};

struct Pipeline {
  std::string id;
  std::string name;
  bool enabled = true;
  Trigger trigger;
  std::vector<Node> nodes;
  std::string migration_error;
};

struct ValidationResult {
  bool ok;
  std::string message;
};

namespace detail {

inline bool contains_id(const std::vector<std::string>& ids, const std::string& id) {
  for (const auto& candidate : ids) {
    if (candidate == id) return true;
  }
  return false;
}

inline bool known_trigger(TriggerKind kind) { return kind != TriggerKind::Unknown; }

inline bool known_node(NodeKind kind) { return kind != NodeKind::Unknown; }

inline bool trigger_accepts_program_id(TriggerKind kind) {
  return kind == TriggerKind::ProcessStart || kind == TriggerKind::ProcessExit ||
         kind == TriggerKind::LeigodSuccess;
}

inline bool trigger_requires_program_id(TriggerKind kind) {
  return kind == TriggerKind::ProcessStart || kind == TriggerKind::ProcessExit;
}

inline bool node_accepts_program_id(NodeKind kind) {
  return kind == NodeKind::StartProgram || kind == NodeKind::StopProgram ||
         kind == NodeKind::StartGame;
}

inline bool node_accepts_value(NodeKind kind) {
  return kind == NodeKind::Delay || kind == NodeKind::SetVolume ||
         kind == NodeKind::SetBrightness || kind == NodeKind::SoundLock ||
         kind == NodeKind::SoundLockLimit || kind == NodeKind::WaitGameExit;
}

inline ValidationResult validate_impl(const Pipeline& p,
                                      const std::vector<std::string>* enabled_program_ids) {
  if (p.id.empty() || p.name.empty()) return {false, "pipeline id and name are required"};
  if (!known_trigger(p.trigger.kind)) return {false, "unknown trigger type"};
  if (p.nodes.empty()) return {false, "pipeline must contain nodes"};
  if (trigger_requires_program_id(p.trigger.kind) && p.trigger.program_id.empty()) {
    return {false, "process trigger requires program id"};
  }
  if (!trigger_accepts_program_id(p.trigger.kind) && !p.trigger.program_id.empty()) {
    return {false, "manual trigger does not take program id"};
  }
  if (enabled_program_ids != nullptr && !p.trigger.program_id.empty() &&
      !contains_id(*enabled_program_ids, p.trigger.program_id)) {
    return {false, "trigger references a program that is not enabled"};
  }

  std::vector<std::string> seen_ids;
  for (const auto& n : p.nodes) {
    if (n.id.empty()) return {false, "node id is required"};
    if (contains_id(seen_ids, n.id)) return {false, "duplicate node id"};
    seen_ids.push_back(n.id);
    if (!known_node(n.kind)) return {false, "unknown node type"};

    if (node_accepts_program_id(n.kind)) {
      if (n.program_id.empty()) return {false, "program node requires program id"};
      if (enabled_program_ids != nullptr &&
          !contains_id(*enabled_program_ids, n.program_id)) {
        return {false, "node references a program that is not enabled"};
      }
    } else if (!n.program_id.empty()) {
      return {false, "node does not take a program id"};
    }

    if (!node_accepts_value(n.kind) && n.value != 0) {
      return {false, "node does not take a value"};
    }

    switch (n.kind) {
      case NodeKind::Delay:
        if (n.value < 0 || n.value > 3600000) return {false, "delay is out of range"};
        break;
      case NodeKind::SetVolume:
      case NodeKind::SetBrightness:
      case NodeKind::SoundLockLimit:
        if (n.value < 0 || n.value > 100) return {false, "node value is out of range"};
        break;
      case NodeKind::SoundLock:
        if (n.value != 0 && n.value != 1) return {false, "sound lock only accepts 0 or 1"};
        break;
      case NodeKind::WaitGameExit:
        if (n.value < 0 || n.value > 3600000) return {false, "wait game exit timeout is out of range"};
        break;
      case NodeKind::StartProgram:
      case NodeKind::StopProgram:
      case NodeKind::StartGame:
      case NodeKind::RestoreSnapshot:
      case NodeKind::StopLeigod:
      case NodeKind::Unknown:
        break;
    }
  }
  return {true, ""};
}

}  // namespace detail

inline ValidationResult validate(const Pipeline& p) { return detail::validate_impl(p, nullptr); }

inline ValidationResult validate(const Pipeline& p,
                                 const std::vector<std::string>& enabled_program_ids) {
  return detail::validate_impl(p, &enabled_program_ids);
}

// ── 进程触发边沿判定 ─────────────────────────────────────────────────────────
// 进程触发器只在状态变化的那一拍触发；同一运行状态（was_alive == is_alive）绝不能再触发，
// 否则每一拍心跳都会重跑一条流水线。第一次采样没有「上一拍」：目标在程序启动时已经运行，
// 是否补发一次由 trigger.fire_if_already_running 决定（旧联动每次首次看到进程都会进入，
// 迁移时把它设为 true 才能保持原语义）。ProcessExit 的第一次采样不算退出边沿。
enum class ProcessEdge { None, Started, Exited };

inline ProcessEdge process_edge(bool was_alive, bool is_alive) {
  if (!was_alive && is_alive) return ProcessEdge::Started;
  if (was_alive && !is_alive) return ProcessEdge::Exited;
  return ProcessEdge::None;
}

inline bool process_edge_matches_trigger(TriggerKind kind, ProcessEdge edge) {
  if (kind == TriggerKind::ProcessStart) return edge == ProcessEdge::Started;
  if (kind == TriggerKind::ProcessExit) return edge == ProcessEdge::Exited;
  return false;
}

inline bool should_trigger_process(const Trigger& trigger, bool had_previous_sample,
                                   bool previous_alive, bool is_alive) {
  if (!had_previous_sample) {
    return trigger.kind == TriggerKind::ProcessStart && is_alive &&
           trigger.fire_if_already_running;
  }
  return process_edge_matches_trigger(trigger.kind,
                                      process_edge(previous_alive, is_alive));
}

// 同一流水线执行中再次触发必须被忽略；不同流水线可以并行。
inline bool can_trigger_when_running(bool pipeline_running) { return !pipeline_running; }

// ── 快照 capture / clear 判定 ────────────────────────────────────────────────
// 一次执行只在第一次改变本软件设置前采集一次快照（valid 已为 true 就不再覆盖），
// 恢复节点用过后必须清空：否则第二次执行会把用户当时的设置覆盖成上一次的旧值。
// 没有快照时执行恢复节点是安全成功（不做事、不报错）。
struct SnapshotState {
  bool valid = false;
};

inline bool should_capture_snapshot(const SnapshotState& state) { return !state.valid; }

inline bool should_restore_snapshot(const SnapshotState& state) { return state.valid; }

inline void mark_snapshot_captured(SnapshotState& state) { state.valid = true; }

inline void clear_snapshot(SnapshotState& state) { state.valid = false; }

inline bool restore_snapshot(SnapshotState& state) {
  state.valid = false;
  return true;
}

enum class RunStatus { Running, Succeeded, Failed, Cancelled };
struct NodeOutcome {
  bool ok = false;
  std::string message;
};
struct RunOutcome {
  RunStatus status = RunStatus::Failed;
  std::string node_id;
  std::string message;
};
template <typename IsCancelled, typename ExecuteNode>
RunOutcome execute_nodes(const Pipeline& pipeline, IsCancelled cancelled, ExecuteNode execute) {
  for (const auto& node : pipeline.nodes) {
    if (cancelled()) return {RunStatus::Cancelled, node.id, "执行已中断"};
    if (!node.enabled) continue;
    const auto result = execute(node);
    if (cancelled()) return {RunStatus::Cancelled, node.id, "执行已中断"};
    if (!result.ok) return {RunStatus::Failed, node.id, result.message};
  }
  return {RunStatus::Succeeded, "", "执行完成"};
}

// 调用方持锁；只按稳定 ID 判定在途状态，配置编辑和禁用不应重置它。
class ActivePipelines {
 public:
  bool try_start(const std::string& id) { return ids_.insert(id).second; }
  bool running(const std::string& id) const { return ids_.count(id) != 0; }
  void finish(const std::string& id) { ids_.erase(id); }

 private:
  std::set<std::string> ids_;
};

}  // namespace automation_pipeline
