// 防止流水线重复触发、节点乱序、延迟中断后仍继续执行以及失败时被误报成功。
#include "automation_pipeline_math.h"

#include <cstdio>

using namespace automation_pipeline;
namespace {
int g_fail = 0;
#define CHECK(cond, name) do { if (!(cond)) { std::printf("FAIL: %s\n", name); ++g_fail; } } while (0)

void run_order() {
  Pipeline p;
  p.nodes = {{"one", NodeKind::SetVolume, 40}, {"skip", NodeKind::Delay, 50, "", false},
             {"two", NodeKind::Delay, 10}, {"three", NodeKind::SoundLock, 1}};
  std::vector<std::string> visited;
  const auto result = execute_nodes(p, [] { return false; }, [&](const Node& node) {
    visited.push_back(node.id);
    return NodeOutcome{true, ""};
  });
  CHECK(result.status == RunStatus::Succeeded, "successful pipeline");
  CHECK((visited == std::vector<std::string>{"one", "two", "three"}), "order and disabled nodes");
}

void failure_stops() {
  Pipeline p;
  p.nodes = {{"one", NodeKind::SetVolume}, {"fail", NodeKind::StartProgram},
             {"never", NodeKind::RestoreSnapshot}};
  int count = 0;
  const auto result = execute_nodes(p, [] { return false; }, [&](const Node& node) {
    ++count;
    return NodeOutcome{node.id != "fail", "launch failed"};
  });
  CHECK(count == 2, "no execution after failed node");
  CHECK(result.status == RunStatus::Failed && result.node_id == "fail" &&
        result.message == "launch failed", "failure identifies node and cause");
}

void interruption_stops() {
  Pipeline p;
  p.nodes = {{"delay", NodeKind::Delay}, {"never", NodeKind::SetVolume}};
  bool interrupted = false;
  int count = 0;
  const auto result = execute_nodes(p, [&] { return interrupted; }, [&](const Node&) {
    ++count;
    interrupted = true;
    return NodeOutcome{false, "interrupted"};
  });
  CHECK(count == 1, "no writes after interrupted delay");
  CHECK(result.status == RunStatus::Cancelled && result.node_id == "delay", "cancellation classified");
}

void active_ids() {
  ActivePipelines active;
  CHECK(active.try_start("a"), "first trigger accepted");
  CHECK(!active.try_start("a"), "same id rejected while active");
  CHECK(active.try_start("b"), "second pipeline can start");
  active.finish("a");
  CHECK(!active.running("a") && active.running("b"), "completion only removes own id");
  CHECK(active.try_start("a"), "completed pipeline can trigger again");
}

void process_edges() {
  Trigger start;
  start.kind = TriggerKind::ProcessStart;
  ProcessSampleState state;
  CHECK(!observe_process_sample(state, start, false), "first sample not alive does not fire");
  CHECK(observe_process_sample(state, start, true), "start edge fires once");
  CHECK(!observe_process_sample(state, start, true), "same alive sample does not repeat");
  CHECK(!observe_process_sample(state, start, false), "exit does not fire a start trigger");

  start.fire_if_already_running = true;
  ProcessSampleState already;
  CHECK(observe_process_sample(already, start, true), "first sample alive can fire when opted in");
  CHECK(!observe_process_sample(already, start, true), "opt-in still fires only at first sample");

  Trigger exit;
  exit.kind = TriggerKind::ProcessExit;
  ProcessSampleState exit_state;
  CHECK(!observe_process_sample(exit_state, exit, false), "first exit sample never fires");
  CHECK(observe_process_sample(exit_state, exit, true) == false, "alive sample is not exit edge");
  CHECK(observe_process_sample(exit_state, exit, false), "exit edge fires after alive");

  ProcessSampleState grace;
  CHECK(!observe_process_sample(grace, exit, true, 0, 5000), "first alive is baseline");
  CHECK(!observe_process_sample(grace, exit, false, 1000, 5000), "short absence starts grace");
  CHECK(!observe_process_sample(grace, exit, true, 2000, 5000), "reappearance cancels grace");
  CHECK(!observe_process_sample(grace, exit, false, 3000, 5000), "second absence starts grace");
  CHECK(observe_process_sample(grace, exit, false, 8000, 5000), "confirmed exit fires after grace");
  CHECK(!observe_process_sample(grace, exit, false, 9000, 5000), "confirmed exit fires once");
}
}

int main() {
  run_order();
  failure_stops();
  interruption_stops();
  active_ids();
  process_edges();
  return g_fail != 0;
}
