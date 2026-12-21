// 防止后台执行器吞掉完成消息、同一流水线重复入队、长延迟阻挡其它流水线或退出。
#include "gui/pipeline_host.h"

#include <chrono>
#include <cstdio>
#include <thread>

using namespace automation_pipeline;
using namespace gui::pipeline_host;
using namespace std::chrono;

namespace {
int g_fail = 0;
#define CHECK(cond, name) do { if (!(cond)) { std::printf("FAIL: %s\n", name); ++g_fail; } } while (0)

Pipeline pipeline(std::string id, NodeKind kind, int value = 0) {
  Pipeline p;
  p.id = p.name = std::move(id);
  p.nodes.push_back({"node", kind, value, "", true});
  return p;
}

bool wait_result(HWND hwnd, UINT msg, const std::string& id, Result& out) {
  const auto deadline = steady_clock::now() + seconds(3);
  bool notified = false;
  while (steady_clock::now() < deadline) {
    MSG notification;
    if (PeekMessageW(&notification, hwnd, msg, msg, PM_REMOVE)) notified = true;
    Result result;
    while (take(result)) {
      if (result.pipeline_id == id && result.kind == EventKind::Finished) {
        out = result;
        return notified;
      }
    }
    std::this_thread::sleep_for(milliseconds(10));
  }
  return false;
}
}

int main() {
  const UINT msg = WM_APP + 123;
  HWND hwnd = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE,
                             nullptr, GetModuleHandleW(nullptr), nullptr);
  CHECK(hwnd != nullptr, "message window created");
  const auto slow = pipeline("slow", NodeKind::Delay, 60000);
  CHECK(trigger(slow, {}).accept == Accept::Unavailable, "closed host rejects trigger");
  start(hwnd, msg);
  CHECK(trigger(slow, {}).accept == Accept::Queued, "delay queued");
  CHECK(trigger(slow, {}).accept == Accept::AlreadyRunning, "duplicate ignored");
  CHECK(trigger(pipeline("fast", NodeKind::RestoreSnapshot), {}).accept == Accept::Queued,
        "second pipeline queued during delay");
  Result result;
  CHECK(wait_result(hwnd, msg, "fast", result), "fast pipeline posts completion message");
  CHECK(result.outcome.status == RunStatus::Succeeded && running("slow"), "parallel completion");
  CHECK(trigger(pipeline("adapter", NodeKind::StopLeigod), {}).accept == Accept::Queued,
        "adapter node queued");
  CHECK(wait_result(hwnd, msg, "adapter", result), "unsupported adapter reports result");
  CHECK(result.outcome.status == RunStatus::Failed && result.outcome.node_id == "node",
        "unsupported adapter identifies failed node");
  const auto before = steady_clock::now();
  stop();
  CHECK(steady_clock::now() - before < seconds(2), "stop interrupts delay");
  CHECK(!running("slow"), "stop clears active state");
  if (hwnd) DestroyWindow(hwnd);
  return g_fail != 0;
}
