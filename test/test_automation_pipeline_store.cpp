// 单元测试：软件联动流水线模型与存储。
//
// 防的症状：
// - 两条节点共用同一 id 时，界面/执行器无法唯一定位节点，后续编辑会改错目标；
// - 引用已删除或停用软件的流水线被保存成「可执行」，触发时静默落空；
// - 节点专属参数缺少约束（声音锁越界、启动软件没填目标），执行器只能猜；
// - 进程触发没有边沿与「启动时目标已运行」判定，会每拍重复触发或漏触发；
// - 同一流水线执行中再次触发没有被忽略（不同流水线可以并行）；
// - 快照每次进入都重拍、恢复后不清空，会把用户原状态覆盖成首次进入时的值；
// - 未知 node type 被静默当成 delay，坏字段让 nlohmann::value 抛异常，整份配置丢失；
// - 旧固定联动迁移漏掉声音锁、雷神停止和退出恢复等待语义，升级后行为悄悄变了；
// - 软件退出流程不能添加「停止雷神加速」，或旧雷神成功流程迁移后仍残留已移除的触发/节点。
#include <cstdio>
#include <string>
#include <vector>
#include "automation_pipeline_math.h"
#include "automation_pipeline_store.h"

namespace {
int g_fail = 0;
#define CHECK(condition, name) do { if (condition) std::printf("[PASS] %s\n", name); else { std::printf("[FAIL] %s\n", name); ++g_fail; } } while (0)

using automation_pipeline::NodeKind;
using automation_pipeline::Pipeline;
using automation_pipeline::TriggerKind;

Pipeline base_pipeline() {
  Pipeline p;
  p.id = "p1";
  p.name = "Game";
  p.trigger.kind = TriggerKind::Manual;
  p.nodes.push_back({"n1", NodeKind::SetVolume, 80});
  return p;
}

void test_validation() {
  Pipeline p = base_pipeline();
  CHECK(automation_pipeline::validate(p).ok, "accepts valid pipeline");
  p.nodes.clear();
  CHECK(!automation_pipeline::validate(p).ok, "rejects empty pipeline");
  p.nodes.push_back({"n2", NodeKind::SetVolume, 101});
  CHECK(!automation_pipeline::validate(p).ok, "rejects volume outside range");
}

void test_validation_duplicates_and_node_parameters() {
  Pipeline p = base_pipeline();
  p.nodes = {{"same", NodeKind::Delay, 10}, {"same", NodeKind::Delay, 20}};
  CHECK(!automation_pipeline::validate(p).ok, "rejects duplicate node ids");

  p.nodes = {{"n", NodeKind::Unknown, 0}};
  CHECK(!automation_pipeline::validate(p).ok, "rejects unknown node kind");

  p.nodes = {{"n", NodeKind::SoundLock, 1}};
  CHECK(automation_pipeline::validate(p).ok, "accepts sound lock on");
  p.nodes = {{"n", NodeKind::SoundLock, 2}};
  CHECK(!automation_pipeline::validate(p).ok, "rejects sound lock outside boolean range");

  p.nodes = {{"n", NodeKind::StartProgram, 0, ""}};
  CHECK(!automation_pipeline::validate(p).ok, "rejects start program without program id");
  p.nodes = {{"n", NodeKind::StartProgram, 0, "game"}};
  CHECK(automation_pipeline::validate(p).ok, "accepts start program with program id");

  // 回归：软件退出后停止雷神加速曾因「需要雷神加速成功触发器」被拒绝。
  p.trigger.kind = TriggerKind::ProcessExit;
  p.trigger.program_id = "game";
  p.nodes = {{"stop", NodeKind::StopLeigod, 0}};
  CHECK(automation_pipeline::validate(p).ok,
        "process exit trigger accepts stop leigod node");
  p.nodes = {{"stop", NodeKind::StopLeigod, 0, "unexpected"}};
  CHECK(!automation_pipeline::validate(p).ok, "rejects program id on leigod stop node");
  p.nodes = {{"stop", NodeKind::StopLeigod, 0}};
  p.trigger.kind = TriggerKind::Manual;
  p.trigger.program_id.clear();
  CHECK(!automation_pipeline::validate(p).ok,
        "manual trigger rejects stop leigod without target software");
  p.nodes = {{"pause", NodeKind::PauseLeigod, 0}};
  CHECK(!automation_pipeline::validate(p).ok,
        "manual trigger rejects pause leigod time node");
  p.trigger.kind = TriggerKind::ProcessExit;
  p.trigger.program_id = "game";
  CHECK(automation_pipeline::validate(p).ok,
        "process exit trigger accepts pause leigod time node");

  p.trigger.kind = TriggerKind::ProcessStart;
  p.trigger.program_id = "game";
  p.nodes = {{"n", NodeKind::WaitGameExit, -1}};
  CHECK(!automation_pipeline::validate(p).ok, "rejects negative wait game exit timeout");
  p.nodes = {{"n", NodeKind::WaitGameExit, 5000}};
  CHECK(automation_pipeline::validate(p).ok, "accepts wait game exit timeout");
  p.nodes = {{"stop", NodeKind::StopLeigod, 0}};
  CHECK(automation_pipeline::validate(p).ok,
        "process start trigger accepts stop leigod node");
  p.trigger.kind = TriggerKind::ProcessExit;
  p.nodes = {{"n", NodeKind::WaitGameExit, 5000}};
  CHECK(!automation_pipeline::validate(p).ok,
        "process exit trigger rejects wait game exit node");

  p.nodes = {{"n", NodeKind::RestoreSnapshot, 5}};
  CHECK(!automation_pipeline::validate(p).ok, "rejects value on parameterless restore node");

  p.nodes = {{"n", NodeKind::Delay, 10}};
  p.trigger.kind = TriggerKind::Unknown;
  CHECK(!automation_pipeline::validate(p).ok, "rejects unknown trigger kind");
  p.trigger.kind = TriggerKind::Manual;
  p.trigger.program_id = "game";
  CHECK(!automation_pipeline::validate(p).ok, "rejects program id on manual trigger");
}

void test_validation_enabled_program_references() {
  Pipeline p = base_pipeline();
  p.trigger.kind = TriggerKind::ProcessStart;
  p.trigger.program_id = "game";
  CHECK(automation_pipeline::validate(p, std::vector<std::string>{"game"}).ok,
        "accepts process trigger referencing enabled program");
  CHECK(!automation_pipeline::validate(p, std::vector<std::string>{}).ok,
        "rejects process trigger with no enabled program reference");
  CHECK(!automation_pipeline::validate(p, std::vector<std::string>{"other"}).ok,
        "rejects process trigger referencing missing program");

  p.trigger.kind = TriggerKind::Manual;
  p.trigger.program_id.clear();
  p.nodes = {{"start", NodeKind::StartProgram, 0, "missing"}};
  CHECK(!automation_pipeline::validate(p, std::vector<std::string>{"game"}).ok,
        "rejects node referencing missing program");
  p.nodes = {{"start", NodeKind::StartProgram, 0, "game"}};
  CHECK(automation_pipeline::validate(p, std::vector<std::string>{"game"}).ok,
        "accepts node referencing enabled program");

  Pipeline exit = base_pipeline();
  exit.trigger.kind = TriggerKind::ProcessExit;
  exit.trigger.program_id = "game";
  exit.nodes = {{"stop", NodeKind::StopLeigod, 0}};
  CHECK(automation_pipeline::validate(exit, std::vector<std::string>{"game"}).ok,
        "accepts process exit stop-leigod flow for enabled program");
  CHECK(!automation_pipeline::validate(exit, std::vector<std::string>{}).ok,
        "rejects process exit stop-leigod flow for missing program");
}

void test_process_edges_and_run_state() {
  using automation_pipeline::ProcessEdge;
  using automation_pipeline::process_edge;
  CHECK(process_edge(false, false) == ProcessEdge::None, "no edge when process absent both samples");
  CHECK(process_edge(false, true) == ProcessEdge::Started, "detects process start edge");
  CHECK(process_edge(true, false) == ProcessEdge::Exited, "detects process exit edge");
  CHECK(process_edge(true, true) == ProcessEdge::None, "no edge while process state unchanged");

  using automation_pipeline::process_edge_matches_trigger;
  CHECK(process_edge_matches_trigger(TriggerKind::ProcessStart, ProcessEdge::Started),
        "process start trigger matches start edge");
  CHECK(!process_edge_matches_trigger(TriggerKind::ProcessStart, ProcessEdge::Exited),
        "process start trigger ignores exit edge");
  CHECK(process_edge_matches_trigger(TriggerKind::ProcessExit, ProcessEdge::Exited),
        "process exit trigger matches exit edge");
  CHECK(!process_edge_matches_trigger(TriggerKind::ProcessExit, ProcessEdge::Started),
        "process exit trigger ignores start edge");

  using automation_pipeline::should_trigger_process;
  automation_pipeline::Trigger start;
  start.kind = TriggerKind::ProcessStart;
  start.fire_if_already_running = false;
  CHECK(!should_trigger_process(start, false, false, true),
        "startup already running does not fire without fire_if_already_running");
  start.fire_if_already_running = true;
  CHECK(should_trigger_process(start, false, false, true),
        "startup already running fires when fire_if_already_running is set");
  CHECK(should_trigger_process(start, true, false, true), "process start edge fires trigger");
  CHECK(!should_trigger_process(start, true, true, true),
        "same running state never re-fires process start trigger");
  CHECK(!should_trigger_process(start, true, true, false),
        "process start trigger ignores exit edge");

  automation_pipeline::Trigger exit;
  exit.kind = TriggerKind::ProcessExit;
  CHECK(!should_trigger_process(exit, false, false, false),
        "initial absent sample is not a process exit event");
  CHECK(should_trigger_process(exit, true, true, false), "process exit edge fires trigger");
  CHECK(!should_trigger_process(exit, true, true, true),
        "same running state never re-fires process exit trigger");
  CHECK(!should_trigger_process(exit, true, false, true), "process exit trigger ignores start edge");

  CHECK(!should_trigger_process(start, true, false, true) == false, "sanity boolean expression");
  automation_pipeline::Trigger manual;
  manual.kind = TriggerKind::Manual;
  CHECK(!should_trigger_process(manual, true, false, true), "manual trigger never fires from process sample");

  CHECK(automation_pipeline::can_trigger_when_running(false), "idle pipeline accepts a trigger");
  CHECK(!automation_pipeline::can_trigger_when_running(true),
        "same running pipeline ignores a second trigger");
}

void test_snapshot_capture_and_clear() {
  using automation_pipeline::SnapshotState;
  SnapshotState snapshot;
  CHECK(automation_pipeline::should_capture_snapshot(snapshot),
        "first state change requests a snapshot capture");
  CHECK(!automation_pipeline::should_restore_snapshot(snapshot),
        "restore node sees no snapshot before any capture");
  CHECK(automation_pipeline::restore_snapshot(snapshot),
        "restore without a snapshot is a safe success");
  automation_pipeline::mark_snapshot_captured(snapshot);
  CHECK(snapshot.valid, "mark snapshot captured sets valid");
  CHECK(!automation_pipeline::should_capture_snapshot(snapshot),
        "subsequent state changes reuse the captured snapshot");
  CHECK(automation_pipeline::should_restore_snapshot(snapshot),
        "restore node consumes a captured snapshot");
  CHECK(automation_pipeline::restore_snapshot(snapshot), "restore succeeds with snapshot");
  CHECK(!snapshot.valid, "restore clears the snapshot");
  CHECK(!automation_pipeline::should_restore_snapshot(snapshot),
        "cleared snapshot is no longer restorable");
  CHECK(automation_pipeline::should_capture_snapshot(snapshot),
        "after clear a new run can capture again");
}

void test_round_trip_and_settings() {
  automation_pipeline::Store store;
  Pipeline p;
  p.id = "p1";
  p.name = "Flow";
  p.enabled = false;
  p.migration_error = "legacy note";
  p.trigger.kind = TriggerKind::ProcessStart;
  p.trigger.program_id = "game";
  p.trigger.fire_if_already_running = true;
  p.nodes.push_back({"delay", NodeKind::Delay, 1500});
  p.nodes.push_back({"bright", NodeKind::SetBrightness, 55, "", false});
  p.nodes.push_back({"start", NodeKind::StartProgram, 0, "game", true});
  p.nodes.push_back({"wait", NodeKind::WaitGameExit, 5000, "", true});
  p.nodes.push_back({"pause", NodeKind::PauseLeigod, 0, "", true});
  store.pipelines.push_back(p);

  nlohmann::json settings;
  automation_pipeline::write_settings(settings, store);
  auto restored = automation_pipeline::read_settings(settings);
  CHECK(restored.pipelines.size() == 1, "round trips pipeline settings");
  CHECK(restored.pipelines[0].trigger.program_id == "game", "round trips trigger program");
  CHECK(restored.pipelines[0].trigger.kind == TriggerKind::ProcessStart, "round trips trigger kind");
  CHECK(restored.pipelines[0].trigger.fire_if_already_running, "round trips fire if already running");
  CHECK(!restored.pipelines[0].enabled && restored.pipelines[0].migration_error == "legacy note",
        "round trips enabled flag and migration error");
  CHECK(restored.pipelines[0].nodes.size() == 5, "round trips all nodes");
  CHECK(restored.pipelines[0].nodes[0].value == 1500, "round trips node parameter");
  CHECK(restored.pipelines[0].nodes[1].kind == NodeKind::SetBrightness &&
            !restored.pipelines[0].nodes[1].enabled,
        "round trips node kind and enabled flag");
  CHECK(restored.pipelines[0].nodes[2].program_id == "game", "round trips node program id");
  CHECK(restored.pipelines[0].nodes[3].kind == NodeKind::WaitGameExit &&
            restored.pipelines[0].nodes[3].value == 5000,
        "round trips wait game exit node");
  CHECK(restored.pipelines[0].nodes[4].kind == NodeKind::PauseLeigod,
        "round trips pause leigod time node");
}

void test_malformed_json_does_not_throw() {
  const nlohmann::json bad = nlohmann::json::parse(R"json({
    "programControl": {
      "pipelines": [
        "not-an-object",
        {"id": 7, "name": false, "enabled": "yes", "migrationError": 3,
         "trigger": {"type": 99, "programId": [], "fireIfAlreadyRunning": "yes"},
         "nodes": [
           {"id": null, "type": 42, "value": "oops", "programId": 3, "enabled": "no"},
           {"id": "n-unknown", "type": "teleport", "value": 5},
           {"id": "n-delay", "type": "delay", "value": "notint"},
           {"id": "n-huge", "type": "set_volume", "value": 999999999999999999}
         ]},
        {"id": "p2", "name": "P2", "nodes": "bad"},
        {"id": "p3", "name": "P3", "nodes": []}
      ]
    }
  })json");

  bool threw = false;
  automation_pipeline::Store parsed;
  try {
    parsed = automation_pipeline::from_json(*bad["programControl"].find("pipelines"));
  } catch (...) {
    threw = true;
  }
  CHECK(!threw, "malformed pipeline JSON never throws");

  bool found_unknown = false;
  bool found_delay = false;
  try {
    for (const auto& p : parsed.pipelines) {
      for (const auto& n : p.nodes) {
        if (n.id == "n-unknown") found_unknown = (n.kind == NodeKind::Unknown);
        if (n.id == "n-delay") found_delay = (n.kind == NodeKind::Delay && n.value == -1);
      }
    }
  } catch (...) {
    threw = true;
  }
  CHECK(!threw, "malformed node fields do not throw after parse");
  CHECK(found_unknown, "unknown node type stays Unknown instead of silently becoming Delay");
  CHECK(found_delay, "non-numeric value is rejected by validation without throwing");

  bool read_threw = false;
  automation_pipeline::Store read_back;
  try {
    read_back = automation_pipeline::read_settings(bad);
  } catch (...) {
    read_threw = true;
  }
  CHECK(!read_threw, "read_settings never throws on malformed pipeline JSON");
  CHECK(read_back.pipelines.size() == 3, "keeps well-formed pipeline shells and skips non-objects");

  threw = false;
  try {
    nlohmann::json scalar = "text";
    automation_pipeline::write_settings(scalar, parsed);
    threw = !(scalar.is_object() && scalar.contains("programControl") &&
              scalar["programControl"].is_object());
  } catch (...) {
    threw = true;
  }
  CHECK(!threw, "write_settings repairs non-object settings without throwing");

  threw = false;
  try {
    nlohmann::json weird = {{"programControl", 5}};
    automation_pipeline::write_settings(weird, parsed);
    threw = !(weird["programControl"].is_object());
  } catch (...) {
    threw = true;
  }
  CHECK(!threw, "write_settings replaces non-object programControl without throwing");

  CHECK(automation_pipeline::read_settings(nlohmann::json::array()).pipelines.empty(),
        "read_settings ignores non-object settings");
  CHECK(automation_pipeline::read_settings({{"programControl", 5}}).pipelines.empty(),
        "read_settings ignores non-object programControl");
  CHECK(automation_pipeline::from_json(nlohmann::json::array()).pipelines.empty(),
        "from_json ignores non-object payload");

  const auto invalid = automation_pipeline::from_json(nlohmann::json::parse(R"({"pipelines":[
    {"id":"same","name":"first","enabled":true,"trigger":{"type":"manual"},"nodes":[{"id":"set","type":"set_volume","value":50},null]},
    {"id":"same","name":"second","enabled":true,"trigger":{"type":"manual"},"nodes":[{"id":"set","type":"set_volume","value":50}]}
  ]})"));
  CHECK(invalid.pipelines.size() == 2 && !invalid.pipelines[0].enabled &&
        !automation_pipeline::validate(invalid.pipelines[0]).ok,
        "a malformed node prevents execution of remaining valid nodes");
  CHECK(!invalid.pipelines[1].enabled && invalid.pipelines[0].id != invalid.pipelines[1].id,
        "duplicate pipeline ids cannot alias the first pipeline");
}

bool has_node(const Pipeline& p, NodeKind kind, int value, const std::string& program = "") {
  for (const auto& n : p.nodes) {
    if (n.kind == kind && n.value == value && n.program_id == program) return true;
  }
  return false;
}

void test_legacy_migration_full_semantics() {
  nlohmann::json settings = nlohmann::json::parse(R"json({
    "programControl": {
      "profiles": [{
        "id": "game", "name": "Game", "enabled": true,
        "automationEnabled": true, "automationFlowName": "Legacy",
        "automationTrigger": "process_start",
        "automationApplyVolume": true, "automationVolume": 70,
        "automationApplyBrightness": true, "automationBrightness": 65,
        "automationApplySoundLock": true,
        "automationStartTarget": true,
        "automationStopLeigod": true,
        "automationGraceSec": 30,
        "automationSoundLock": true
      }]
    }
  })json");
  auto result = automation_pipeline::read_settings(settings);
  CHECK(result.pipelines.size() == 1, "migrates legacy automation fields");
  CHECK(result.pipelines[0].id == "game-automation", "migration derives stable pipeline id");
  CHECK(result.pipelines[0].name == "Legacy" && !result.pipelines[0].enabled,
         "migration requires review before automatic execution");
  CHECK(result.pipelines[0].trigger.kind == TriggerKind::ProcessStart &&
            result.pipelines[0].trigger.program_id == "game" &&
            result.pipelines[0].trigger.fire_if_already_running,
        "migrates legacy trigger and startup already-running semantics");
  CHECK(!result.pipelines[0].migration_error.empty(), "migration records review requirement");

  const auto& p = result.pipelines[0];
  CHECK(has_node(p, NodeKind::SetVolume, 70), "migration carries volume value");
  CHECK(has_node(p, NodeKind::SetBrightness, 65), "migration carries brightness value");
  CHECK(has_node(p, NodeKind::SoundLock, 1), "migration carries sound lock switch");
  CHECK(!has_node(p, NodeKind::StartProgram, 0, "game"),
        "process start trigger does not relaunch target");
  CHECK(has_node(p, NodeKind::WaitGameExit, 0), "migration contains wait game exit node");
  CHECK(!has_node(p, NodeKind::StopLeigod, 0), "ordinary trigger does not stop leigod");
  CHECK(has_node(p, NodeKind::Delay, 30000), "migration carries restore grace delay in ms");
  CHECK(has_node(p, NodeKind::RestoreSnapshot, 0), "migration adds explicit restore snapshot node");

  CHECK(automation_pipeline::validate(p, std::vector<std::string>{"game"}).ok,
        "full legacy migration is an executable pipeline");
}

void test_legacy_migration_toggles_and_errors() {
  nlohmann::json toggles_off = nlohmann::json::parse(R"json({
    "programControl": {
      "profiles": [{
        "id": "game", "name": "Game", "enabled": true,
        "automationEnabled": true, "automationTrigger": "leigod_success",
        "automationApplyVolume": false, "automationApplyBrightness": false,
        "automationApplySoundLock": false, "automationStartTarget": false,
        "automationStopLeigod": false, "automationGraceSec": 120
      }]
    }
  })json");
  auto off = automation_pipeline::read_settings(toggles_off);
  CHECK(off.pipelines.size() == 1 && off.pipelines[0].trigger.kind == TriggerKind::ProcessStart &&
            off.pipelines[0].trigger.program_id == "game" && !off.pipelines[0].enabled,
        "migrates removed leigod success trigger to process start");
  CHECK(!has_node(off.pipelines[0], NodeKind::SetVolume, 80) &&
            !has_node(off.pipelines[0], NodeKind::SetBrightness, 70) &&
            !has_node(off.pipelines[0], NodeKind::SoundLock, 1) &&
            !has_node(off.pipelines[0], NodeKind::StartProgram, 0, "game") &&
            !has_node(off.pipelines[0], NodeKind::StopLeigod, 0),
        "disabled legacy toggles do not create corresponding nodes");

  nlohmann::json unknown_trigger = nlohmann::json::parse(R"json({
    "programControl": {"profiles": [{
      "id": "game", "name": "Game", "enabled": true,
      "automationEnabled": true, "automationTrigger": "bogus",
      "automationApplyVolume": true, "automationVolume": 70
    }]}
  })json");
  auto bad = automation_pipeline::read_settings(unknown_trigger);
  CHECK(bad.pipelines.size() == 1 && !bad.pipelines[0].enabled,
        "unmappable legacy trigger produces disabled pipeline");
  CHECK(!bad.pipelines[0].migration_error.empty(),
        "unmappable legacy trigger records migration error");
  CHECK(!automation_pipeline::validate(bad.pipelines[0]).ok,
        "disabled unmappable migration is not executable");

  nlohmann::json disabled_profile = nlohmann::json::parse(R"json({
    "programControl": {"profiles": [{
      "id": "game", "name": "Game", "enabled": false,
      "automationEnabled": true, "automationTrigger": "process_start"
    }]}
  })json");
  auto disabled = automation_pipeline::read_settings(disabled_profile);
  CHECK(disabled.pipelines.size() == 1 && !disabled.pipelines[0].enabled,
        "legacy disabled profile migrates to a disabled pipeline");
  CHECK(!disabled.pipelines[0].migration_error.empty(),
         "legacy disabled profile also records review requirement");

  nlohmann::json sound_lock_fallback = nlohmann::json::parse(R"json({
    "programControl": {"profiles": [{
      "id": "game", "name": "Game", "enabled": true,
      "automationEnabled": true, "automationTrigger": "process_start",
      "automationApplyVolume": false, "automationApplyBrightness": false,
      "automationStartTarget": false, "automationSoundLock": false
    }]}
  })json");
  auto fallback = automation_pipeline::read_settings(sound_lock_fallback);
  CHECK(fallback.pipelines.size() == 1 &&
            !has_node(fallback.pipelines[0], NodeKind::SoundLock, 1),
        "legacy automationSoundLock false is honored when new apply field is absent");

  nlohmann::json bad_types = nlohmann::json::parse(R"json({
    "programControl": {"profiles": [{
      "id": "game", "name": "Game", "enabled": true,
      "automationEnabled": true, "automationTrigger": 123,
      "automationApplyVolume": "yes", "automationVolume": "x",
      "automationGraceSec": [], "automationApplyBrightness": null
    }]}
  })json");
  bool threw = false;
  try {
    auto safe = automation_pipeline::read_settings(bad_types);
    CHECK(safe.pipelines.size() == 1, "legacy profile with wrong-typed fields still migrates safely");
  } catch (...) {
    threw = true;
  }
  CHECK(!threw, "legacy profile wrong-typed fields never throw");
}

void test_legacy_leigod_migration_without_success_trigger() {
  nlohmann::json settings = nlohmann::json::parse(R"json({
    "programControl": {
      "profiles": [{
        "id": "game", "name": "Game", "enabled": true,
        "automationEnabled": true, "automationFlowName": "PUBG",
        "automationTrigger": "leigod_success",
        "automationApplyVolume": true, "automationVolume": 70,
        "automationApplyBrightness": true, "automationBrightness": 65,
        "automationApplySoundLock": false,
        "automationStartTarget": true,
        "automationStopLeigod": true,
        "automationGraceSec": 30
      }]
    }
  })json");
  auto result = automation_pipeline::read_settings(settings);
  CHECK(result.pipelines.size() == 1, "migrates legacy leigod flow");
  const auto& p = result.pipelines[0];
  CHECK(p.trigger.kind == TriggerKind::ProcessStart && p.trigger.program_id == "game",
        "legacy leigod trigger becomes software start trigger");
  CHECK(!p.enabled && !p.migration_error.empty(),
        "legacy leigod migration requires review before enabling");
  CHECK(!has_node(p, NodeKind::StartProgram, 0, "game"),
        "legacy leigod migration no longer auto-launches the game");
  CHECK(has_node(p, NodeKind::WaitGameExit, 0) && has_node(p, NodeKind::PauseLeigod, 0),
        "legacy leigod migration keeps wait-exit and stop-leigod actions");
  CHECK(automation_pipeline::validate(p, std::vector<std::string>{"game"}).ok,
        "migrated leigod flow is executable after review");
}

void test_stored_leigod_pipeline_migrates() {
  const nlohmann::json legacy = nlohmann::json::parse(R"json({
    "pipelines": [{
      "id": "p1", "name": "PUBG", "enabled": true,
      "trigger": {"type": "leigod_success", "programId": "game"},
      "nodes": [
        {"id": "start", "type": "start_game", "programId": "game", "value": 0, "enabled": true},
        {"id": "volume", "type": "set_volume", "value": 60, "programId": "", "enabled": true},
        {"id": "wait", "type": "wait_game_exit", "value": 0, "programId": "", "enabled": true},
        {"id": "stop", "type": "stop_leigod", "value": 0, "programId": "", "enabled": true}
      ]
    }]
  })json");
  auto migrated = automation_pipeline::from_json(legacy);
  CHECK(migrated.pipelines.size() == 1, "keeps stored legacy pipeline");
  const auto& p = migrated.pipelines[0];
  CHECK(p.trigger.kind == TriggerKind::ProcessStart && p.trigger.program_id == "game",
        "stored leigod success trigger becomes software start");
  CHECK(!p.enabled && !p.migration_error.empty(),
        "stored leigod pipeline is disabled until user confirms");
  CHECK(!has_node(p, NodeKind::StartProgram, 0, "game") &&
            has_node(p, NodeKind::SetVolume, 60) &&
            has_node(p, NodeKind::WaitGameExit, 0) && has_node(p, NodeKind::PauseLeigod, 0),
        "stored migration drops start-game node and keeps the remaining actions");
  CHECK(automation_pipeline::validate(p, std::vector<std::string>{"game"}).ok,
        "stored migrated pipeline validates after review");

  const nlohmann::json no_target = nlohmann::json::parse(R"json({
    "pipelines": [{
      "id": "p2", "name": "Old", "enabled": true,
      "trigger": {"type": "leigod_success", "programId": ""},
      "nodes": [
        {"id": "start", "type": "start_game", "programId": "game", "value": 0, "enabled": true},
        {"id": "stop", "type": "stop_leigod", "value": 0, "programId": "", "enabled": true}
      ]
    }]
  })json");
  auto invalid = automation_pipeline::from_json(no_target);
  CHECK(invalid.pipelines.size() == 1 &&
            invalid.pipelines[0].trigger.kind == TriggerKind::Unknown &&
            !automation_pipeline::validate(invalid.pipelines[0]).ok,
        "legacy leigod trigger without target software requires choosing a trigger");
  CHECK(has_node(invalid.pipelines[0], NodeKind::PauseLeigod, 0),
        "legacy leigod pipeline keeps stop node for the user to reuse");
}

// Regression: old stop nodes must migrate to account billing pause,
// without losing node order, IDs, disabled flags, or changing the trigger.
void test_stop_leigod_alias_migration() {
  const auto legacy = nlohmann::json::parse(R"json({"pipelines":[{
    "id":"legacy-stop", "name":"Exit", "enabled":true,
    "trigger":{"type":"process_exit","programId":"game"},
    "nodes":[
      {"id":"stop","type":"stop_leigod","enabled":true},
      {"id":"disabled","type":"stop_leigod","enabled":false},
      {"id":"restore","type":"restore_snapshot","enabled":true}
    ]
  }]})json");
  const auto migrated = automation_pipeline::from_json(legacy);
  CHECK(migrated.pipelines.size() == 1, "keeps old stop pipeline");
  const auto& p = migrated.pipelines[0];
  CHECK(p.enabled && p.trigger.kind == TriggerKind::ProcessExit &&
        p.trigger.program_id == "game", "preserves exit trigger and enabled state");
  CHECK(p.nodes.size() == 3 && p.nodes[0].id == "stop" &&
        p.nodes[0].kind == NodeKind::PauseLeigod && p.nodes[0].enabled &&
        p.nodes[1].id == "disabled" && p.nodes[1].kind == NodeKind::PauseLeigod &&
        !p.nodes[1].enabled && p.nodes[2].kind == NodeKind::RestoreSnapshot,
        "migrates all stop nodes preserving order and flags");
  const auto saved = automation_pipeline::to_json(migrated);
  const auto reloaded = automation_pipeline::from_json(saved);
  CHECK(saved.dump().find("stop_leigod") == std::string::npos &&
        reloaded.pipelines[0].nodes[0].kind == NodeKind::PauseLeigod,
        "saves and reloads using the unified pause node");
}

}  // namespace

int main() {
  test_stop_leigod_alias_migration();
  test_validation();
  test_validation_duplicates_and_node_parameters();
  test_validation_enabled_program_references();
  test_process_edges_and_run_state();
  test_snapshot_capture_and_clear();
  test_round_trip_and_settings();
  test_malformed_json_does_not_throw();
  test_legacy_migration_full_semantics();
  test_legacy_migration_toggles_and_errors();
  test_legacy_leigod_migration_without_success_trigger();
  test_stored_leigod_pipeline_migrates();
  return g_fail ? 1 : 0;
}
