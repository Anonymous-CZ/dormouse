#pragma once

#include <atomic>
#include <functional>
#include <optional>
#include "automation_pipeline_math.h"
#include "gui/program_runner.h"

namespace gui::pipeline_host {

enum class Accept { Queued, AlreadyRunning, Disabled, Invalid, Unavailable };
struct TriggerResult {
  Accept accept = Accept::Unavailable;
  std::string message;
  uint64_t run_id = 0;
};

enum class EventKind { NodeStarted, NodeFinished, Finished };
struct Result {
  EventKind kind = EventKind::Finished;
  std::string pipeline_id;
  uint64_t run_id = 0;
  automation_pipeline::RunOutcome outcome;
  // 软件节点的原始启停结果由 UI 线程沿用 program_host 的记账及持久化路径。
  std::optional<program_runner::Result> program;
  bool system_changed = false;
};

// 可选雷神适配器，工作线程调用。未配置时专用节点明确失败。适配器自行保证并发安全，
// 长时间等待须轮询 abort；函数及捕获的对象必须存活到本次执行结束。
using LeigodAdapter = std::function<automation_pipeline::NodeOutcome(
    const automation_pipeline::Node&, const std::atomic<bool>& abort)>;

// 生命周期和触发由 UI 线程调用。后台只读配置快照，通过 PostMessage 通知 UI 取结果。
void start(HWND hwnd, UINT msg_result);
void stop();
bool running(const std::string& pipeline_id);
TriggerResult trigger(automation_pipeline::Pipeline pipeline, program_store::Store programs,
                      LeigodAdapter leigod = {});
bool take(Result& out);
}  // namespace gui::pipeline_host
