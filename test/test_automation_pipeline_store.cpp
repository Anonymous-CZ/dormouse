#include <cstdio>
#include <string>
#include "automation_pipeline_math.h"
#include "automation_pipeline_store.h"

namespace {
int g_fail = 0;
#define CHECK(condition, name) do { if (condition) std::printf("[PASS] %s\n", name); else { std::printf("[FAIL] %s\n", name); ++g_fail; } } while (0)

void test_validation() {
  automation_pipeline::Pipeline p;
  p.id = "p1"; p.name = "Game";
  p.trigger.kind = automation_pipeline::TriggerKind::Manual;
  p.nodes.push_back({"n1", automation_pipeline::NodeKind::SetVolume, 80});
  CHECK(automation_pipeline::validate(p).ok, "accepts valid pipeline");
  p.nodes.clear();
  CHECK(!automation_pipeline::validate(p).ok, "rejects empty pipeline");
  p.nodes.push_back({"n2", automation_pipeline::NodeKind::SetVolume, 101});
  CHECK(!automation_pipeline::validate(p).ok, "rejects volume outside range");
}

void test_round_trip_and_settings() {
  automation_pipeline::Store store;
  automation_pipeline::Pipeline p;
  p.id = "p1"; p.name = "Flow"; p.trigger.kind = automation_pipeline::TriggerKind::ProcessStart; p.trigger.program_id = "game"; p.trigger.fire_if_already_running = true;
  p.nodes.push_back({"delay", automation_pipeline::NodeKind::Delay, 1500});
  store.pipelines.push_back(p);
  nlohmann::json settings;
  automation_pipeline::write_settings(settings, store);
  auto restored = automation_pipeline::read_settings(settings);
  CHECK(restored.pipelines.size() == 1 && restored.pipelines[0].trigger.program_id == "game", "round trips pipeline settings");
  CHECK(restored.pipelines[0].nodes[0].value == 1500, "round trips node parameter");
}

void test_legacy_migration() {
  nlohmann::json settings = {{"programControl", { {"profiles", {{{"id","game"},{"name","Game"},{"automationEnabled",true},{"automationFlowName","Legacy"},{"automationTrigger","process_start"},{"automationApplyVolume",true},{"automationVolume",70},{"automationStartTarget",true}}}} }}};
  auto result = automation_pipeline::read_settings(settings);
  CHECK(result.pipelines.size() == 1, "migrates legacy automation fields");
  CHECK(result.pipelines[0].name == "Legacy" && result.pipelines[0].enabled, "preserves legacy name and enabled state");
  CHECK(result.pipelines[0].nodes.size() >= 2, "migration creates ordered nodes");
}
}
int main() { test_validation(); test_round_trip_and_settings(); test_legacy_migration(); return g_fail ? 1 : 0; }
