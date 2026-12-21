#pragma once
#include <string>
#include <vector>
namespace automation_pipeline {
enum class TriggerKind { Manual, ProcessStart, ProcessExit, LeigodSuccess };
enum class NodeKind { Delay, StartProgram, StopProgram, SetVolume, SetBrightness, SoundLock, SoundLockLimit, RestoreSnapshot, StartGame, WaitGameExit, StopLeigod };
struct Trigger { TriggerKind kind = TriggerKind::Manual; std::string program_id; bool fire_if_already_running = false; };
struct Node { std::string id; NodeKind kind = NodeKind::Delay; int value = 0; std::string program_id; bool enabled = true; };
struct Pipeline { std::string id; std::string name; bool enabled = true; Trigger trigger; std::vector<Node> nodes; std::string migration_error; };
struct ValidationResult { bool ok; std::string message; };
inline ValidationResult validate(const Pipeline& p) {
  if (p.id.empty() || p.name.empty()) return {false, "pipeline id and name are required"};
  if (p.nodes.empty()) return {false, "pipeline must contain nodes"};
  if ((p.trigger.kind == TriggerKind::ProcessStart || p.trigger.kind == TriggerKind::ProcessExit) && p.trigger.program_id.empty()) return {false, "process trigger requires program id"};
  for (const auto& n : p.nodes) {
    if (n.id.empty()) return {false, "node id is required"};
    if (n.kind == NodeKind::Delay && (n.value < 0 || n.value > 3600000)) return {false, "delay is out of range"};
    if ((n.kind == NodeKind::SetVolume || n.kind == NodeKind::SetBrightness || n.kind == NodeKind::SoundLockLimit) && (n.value < 0 || n.value > 100)) return {false, "node value is out of range"};
    if ((n.kind == NodeKind::StartProgram || n.kind == NodeKind::StopProgram) && n.program_id.empty()) return {false, "program node requires program id"};
  }
  return {true, ""};
}
}
