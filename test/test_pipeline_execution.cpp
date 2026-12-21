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
}

int main() {
  run_order();
  failure_stops();
  interruption_stops();
  active_ids();
  return g_fail != 0;
}
