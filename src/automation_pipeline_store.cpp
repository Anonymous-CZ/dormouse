#include "automation_pipeline_store.h"

#include <limits>
#include <utility>

namespace automation_pipeline {
namespace {

const char* trigger_name(TriggerKind kind) {
  switch (kind) {
    case TriggerKind::ProcessStart: return "process_start";
    case TriggerKind::ProcessExit: return "process_exit";
    case TriggerKind::Unknown: return "unknown";
    case TriggerKind::Manual: break;
  }
  return "manual";
}

TriggerKind parse_trigger(const std::string& value) {
  if (value == "process_start") return TriggerKind::ProcessStart;
  if (value == "process_exit") return TriggerKind::ProcessExit;
  if (value == "manual") return TriggerKind::Manual;
  // 旧的 "leigod_success" 由 from_json 迁移为软件启动触发，不再作为合法触发器。
  return TriggerKind::Unknown;
}

const char* node_name(NodeKind kind) {
  switch (kind) {
    case NodeKind::StartProgram: return "start_program";
    case NodeKind::StopProgram: return "stop_program";
    case NodeKind::SetVolume: return "set_volume";
    case NodeKind::SetBrightness: return "set_brightness";
    case NodeKind::SoundLock: return "sound_lock";
    case NodeKind::SoundLockLimit: return "sound_lock_limit";
    case NodeKind::RestoreSnapshot: return "restore_snapshot";
    case NodeKind::WaitGameExit: return "wait_game_exit";
    case NodeKind::StopLeigod: return "pause_leigod";
    case NodeKind::PauseLeigod: return "pause_leigod";
    case NodeKind::Unknown: return "unknown";
    case NodeKind::Delay: break;
  }
  return "delay";
}

NodeKind parse_node(const std::string& value) {
  if (value == "delay") return NodeKind::Delay;
  if (value == "start_program") return NodeKind::StartProgram;
  if (value == "stop_program") return NodeKind::StopProgram;
  if (value == "set_volume") return NodeKind::SetVolume;
  if (value == "set_brightness") return NodeKind::SetBrightness;
  if (value == "sound_lock") return NodeKind::SoundLock;
  if (value == "sound_lock_limit") return NodeKind::SoundLockLimit;
  if (value == "restore_snapshot") return NodeKind::RestoreSnapshot;
  if (value == "wait_game_exit") return NodeKind::WaitGameExit;
  // Legacy stop nodes now only pause account billing time.
  if (value == "stop_leigod") return NodeKind::PauseLeigod;
  if (value == "pause_leigod") return NodeKind::PauseLeigod;
  return NodeKind::Unknown;  // 未知 type 不能静默当 delay
}

// 下面三个读取器只做类型检查再取字段：nlohmann::json::value() 在字段类型不符时会抛
// type_error，而这里的输入来自用户磁盘上的配置，坏字段只应回退默认值，不能把整份配置带崩。
std::string read_string(const nlohmann::json& object, const char* key,
                        const std::string& fallback) {
  const auto it = object.find(key);
  if (it == object.end() || !it->is_string()) return fallback;
  return it->get<std::string>();
}

bool read_bool(const nlohmann::json& object, const char* key, bool fallback) {
  const auto it = object.find(key);
  if (it == object.end() || !it->is_boolean()) return fallback;
  return it->get<bool>();
}

int read_int(const nlohmann::json& object, const char* key, int fallback) {
  const auto it = object.find(key);
  if (it == object.end()) return fallback;
  if (it->is_number_unsigned()) {
    const uint64_t value = it->get<uint64_t>();
    if (value > static_cast<uint64_t>(std::numeric_limits<int>::max())) return fallback;
    return static_cast<int>(value);
  }
  if (it->is_number_integer()) {
    const int64_t value = it->get<int64_t>();
    if (value < std::numeric_limits<int>::min() || value > std::numeric_limits<int>::max()) {
      return fallback;
    }
    return static_cast<int>(value);
  }
  return fallback;
}

void add_node(Pipeline& pipeline, std::string id, NodeKind kind, int value = 0,
              std::string program_id = "") {
  Node node;
  node.id = std::move(id);
  node.kind = kind;
  node.value = value;
  node.program_id = std::move(program_id);
  pipeline.nodes.push_back(std::move(node));
}

// 旧固定联动字段 -> 流水线。默认值与 program_store::from_json 的读取缺省保持一致：
// 老配置里没有的字段不能当 false。数值越界按旧解析器的兜底值回填，而不是生成非法节点。
Pipeline migrate_legacy_profile(const nlohmann::json& item) {
  Pipeline pipeline;
  const std::string profile_id = read_string(item, "id", "");
  pipeline.id = profile_id + "-automation";
  pipeline.name = read_string(item, "automationFlowName", "流程 1");
  if (pipeline.name.empty()) pipeline.name = "流程 1";
  // 旧流程的触发、恢复语义存在差异，迁移后由用户检查并启用，避免升级时自动执行。
  pipeline.enabled = false;
  pipeline.migration_error = "旧联动已迁移，请确认节点顺序及退出后的恢复等待时间后重新保存并启用";

  const std::string legacy_trigger = read_string(item, "automationTrigger", "process_start");
  const bool leigod_trigger = legacy_trigger == "leigod_success";
  // 「雷神加速成功」触发器已移除：旧雷神流程改为「软件启动」触发，由用户启动游戏，
  // 不再在加速成功后自动启动。迁移结果仍需用户确认后重新启用。
  pipeline.trigger.kind = leigod_trigger ? TriggerKind::ProcessStart
                                         : parse_trigger(legacy_trigger);
  pipeline.trigger.program_id = profile_id;
  // 旧 tick 第一次看到进程存活就进入联动，相当于「启动时已运行也立即触发」。
  pipeline.trigger.fire_if_already_running = true;
  if (leigod_trigger) {
    pipeline.migration_error =
        "旧「雷神加速成功」联动已改为「软件启动」触发，不再自动启动游戏；"
        "请确认触发软件与节点后重新保存并启用";
  }

  int volume = read_int(item, "automationVolume", 80);
  if (volume < 0 || volume > 100) volume = 80;
  int brightness = read_int(item, "automationBrightness", 70);
  if (brightness < 0 || brightness > 100) brightness = 70;
  int grace_sec = read_int(item, "automationGraceSec", 120);
  if (grace_sec < 1 || grace_sec > 3600) grace_sec = 120;

  const auto sound_lock_it = item.find("automationApplySoundLock");
  const bool apply_sound_lock = sound_lock_it != item.end()
                                    ? read_bool(item, "automationApplySoundLock", true)
                                    : read_bool(item, "automationSoundLock", true);

  if (read_bool(item, "automationApplyVolume", true)) {
    add_node(pipeline, "volume", NodeKind::SetVolume, volume);
  }
  if (read_bool(item, "automationApplyBrightness", true)) {
    add_node(pipeline, "brightness", NodeKind::SetBrightness, brightness);
  }
  if (apply_sound_lock) add_node(pipeline, "sound_lock", NodeKind::SoundLock, 1);

  // 旧程序在目标进程退出、等待 grace 秒后恢复快照，并在退出后按开关停雷神。
  add_node(pipeline, "wait_game_exit", NodeKind::WaitGameExit);
  if (leigod_trigger && read_bool(item, "automationStopLeigod", false)) {
    add_node(pipeline, "stop_leigod", NodeKind::PauseLeigod);
  }
  add_node(pipeline, "restore_delay", NodeKind::Delay, grace_sec * 1000);
  add_node(pipeline, "restore_snapshot", NodeKind::RestoreSnapshot);
  return pipeline;
}

std::vector<std::string> collect_profile_ids(const nlohmann::json& profiles) {
  std::vector<std::string> ids;
  for (const auto& item : profiles) {
    if (!item.is_object()) continue;
    const std::string id = read_string(item, "id", "");
    if (!id.empty()) ids.push_back(id);
  }
  return ids;
}

}  // namespace

nlohmann::json to_json(const Store& store) {
  nlohmann::json pipelines = nlohmann::json::array();
  for (const auto& pipeline : store.pipelines) {
    nlohmann::json nodes = nlohmann::json::array();
    for (const auto& node : pipeline.nodes) {
      nodes.push_back({{"id", node.id},
                       {"type", node_name(node.kind)},
                       {"value", node.value},
                       {"programId", node.program_id},
                       {"enabled", node.enabled}});
    }
    pipelines.push_back({{"id", pipeline.id},
                         {"name", pipeline.name},
                         {"enabled", pipeline.enabled},
                         {"migrationError", pipeline.migration_error},
                         {"trigger",
                          {{"type", trigger_name(pipeline.trigger.kind)},
                           {"programId", pipeline.trigger.program_id},
                           {"fireIfAlreadyRunning", pipeline.trigger.fire_if_already_running}}},
                         {"nodes", nodes}});
  }
  return {{"version", 1}, {"pipelines", pipelines}};
}

Store from_json(const nlohmann::json& value) {
  Store store;
  const nlohmann::json* pipeline_list = nullptr;
  if (value.is_object()) {
    const auto it = value.find("pipelines");
    if (it != value.end() && it->is_array()) pipeline_list = &*it;
  } else if (value.is_array()) {
    pipeline_list = &value;
  }
  if (pipeline_list == nullptr) return store;

  std::vector<std::string> seen_ids;
  for (const auto& item : *pipeline_list) {
    if (!item.is_object()) continue;
    Pipeline pipeline;
    pipeline.id = read_string(item, "id", "");
    pipeline.name = read_string(item, "name", "");
    pipeline.enabled = read_bool(item, "enabled", false);
    pipeline.migration_error = read_string(item, "migrationError", "");
    bool legacy_leigod_trigger = false;
    const auto trigger = item.find("trigger");
    if (trigger != item.end() && trigger->is_object()) {
      const std::string raw_type = read_string(*trigger, "type", "unknown");
      pipeline.trigger.program_id = read_string(*trigger, "programId", "");
      pipeline.trigger.fire_if_already_running = read_bool(*trigger, "fireIfAlreadyRunning", false);
      if (raw_type == "leigod_success") {
        legacy_leigod_trigger = true;
        pipeline.trigger.kind = pipeline.trigger.program_id.empty() ? TriggerKind::Unknown
                                                                   : TriggerKind::ProcessStart;
        const std::string note =
            "已移除「雷神加速成功」触发器，旧流程改为「软件启动」触发（不再自动启动游戏）；"
            "请确认触发软件与节点后保存并启用";
        pipeline.migration_error =
            pipeline.migration_error.empty() ? note : pipeline.migration_error + "；" + note;
        pipeline.enabled = false;
      } else {
        pipeline.trigger.kind = parse_trigger(raw_type);
      }
    } else pipeline.trigger.kind = TriggerKind::Unknown;
    const auto nodes = item.find("nodes");
    if (nodes != item.end() && nodes->is_array()) {
      for (const auto& raw_node : *nodes) {
        Node node;
        if (!raw_node.is_object()) {
          node.id = "invalid-node-" + std::to_string(pipeline.nodes.size());
          node.kind = NodeKind::Unknown;
          pipeline.nodes.push_back(std::move(node));
          continue;
        }
        const std::string raw_type = read_string(raw_node, "type", "unknown");
        // 「启动游戏」节点只服务于已移除的雷神加速成功流程；旧雷神流程迁移后由
        // 软件启动触发，保留该节点会重复启动游戏或变成未知节点，直接去掉并让用户确认。
        if (legacy_leigod_trigger && raw_type == "start_game") continue;
        node.id = read_string(raw_node, "id", "");
        node.kind = parse_node(raw_type);
        // 缺失或损坏的参数不能变成一个合法的 0% 音量或关闭声音锁节点。
        node.value = read_int(raw_node, "value", detail::node_accepts_value(node.kind) ? -1 : 0);
        node.program_id = read_string(raw_node, "programId", "");
        node.enabled = read_bool(raw_node, "enabled", true);
        if (raw_node.contains("enabled") && !raw_node["enabled"].is_boolean()) {
          node.kind = NodeKind::Unknown;
          node.enabled = false;
        }
        pipeline.nodes.push_back(std::move(node));
      }
    }
    if (pipeline.id.empty() || detail::contains_id(seen_ids, pipeline.id)) {
      const auto original_id = pipeline.id;
      size_t suffix = store.pipelines.size();
      do {
        pipeline.id = "invalid-pipeline-" + std::to_string(suffix++);
      } while (detail::contains_id(seen_ids, pipeline.id));
      pipeline.enabled = false;
      pipeline.migration_error = original_id.empty() ? "流水线 ID 缺失，请检查配置" : "流水线 ID 重复，请检查配置";
    }
    seen_ids.push_back(pipeline.id);
    const auto validation = validate(pipeline);
    if (!validation.ok) pipeline.enabled = false;
    store.pipelines.push_back(std::move(pipeline));
  }
  return store;
}

Store read_settings(const nlohmann::json& settings) {
  Store store;
  if (!settings.is_object()) return store;
  const auto program_control = settings.find("programControl");
  if (program_control == settings.end() || !program_control->is_object()) return store;

  const auto pipelines = program_control->find("pipelines");
  if (pipelines != program_control->end()) {
    if (!pipelines->is_array()) return store;
    return from_json(*program_control);
  }

  const auto profiles = program_control->find("profiles");
  if (profiles == program_control->end() || !profiles->is_array()) return store;

  const std::vector<std::string> program_ids = collect_profile_ids(*profiles);
  for (const auto& item : *profiles) {
    if (!item.is_object() || !read_bool(item, "automationEnabled", false)) continue;
    Pipeline pipeline = migrate_legacy_profile(item);
    const ValidationResult validation = validate(pipeline, program_ids);
    if (!validation.ok) {
      pipeline.enabled = false;
      pipeline.migration_error = "无法无损迁移旧联动配置：" + validation.message;
    }
    store.pipelines.push_back(std::move(pipeline));
  }
  return store;
}

void write_settings(nlohmann::json& settings, const Store& store) {
  if (!settings.is_object()) settings = nlohmann::json::object();
  const auto program_control = settings.find("programControl");
  if (program_control == settings.end() || !program_control->is_object()) {
    settings["programControl"] = nlohmann::json::object();
  }
  settings["programControl"]["pipelines"] = to_json(store)["pipelines"];
}

}  // namespace automation_pipeline
