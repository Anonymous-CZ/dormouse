// 防止后台执行器吞掉完成消息、同一流水线重复入队、长延迟阻挡其它流水线或退出。
// 流水线可反复关闭声音锁。关闭后不应定时发布空快照，退出也不能卡在等待开关的线程上。
#include "gui/pipeline_host.h"
#include "sound_lock.h"

#include <chrono>
#include <cstdio>
#include <thread>

using namespace automation_pipeline;
using namespace gui::pipeline_host;
using std::chrono::milliseconds;
using std::chrono::seconds;
using std::chrono::steady_clock;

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

void check_disabled_sound_lock() {
  // 全程关闭，不打开音频设备、不改会话音量。
  sound_lock::set_enabled(false);
  sound_lock::start();
  sound_lock::Levels first, last;
  const auto deadline = steady_clock::now() + seconds(3);
  while (steady_clock::now() < deadline && !sound_lock::take_levels(first)) {
    std::this_thread::sleep_for(milliseconds(10));
  }
  CHECK(first.seq != 0 && first.silent && sound_lock::running(), "disabled sound lock ready");
  sound_lock::set_enabled(false);
  std::this_thread::sleep_for(milliseconds(450));
  CHECK(sound_lock::take_levels(last) && last.seq == first.seq, "disabled sound lock stays idle");
  sound_lock::stop();
  CHECK(!sound_lock::running(), "stop wakes disabled sound lock");
  sound_lock::start();
  sound_lock::stop();
  CHECK(!sound_lock::running(), "stop during sound lock startup");
}
}

int main() {
  check_disabled_sound_lock();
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
  program_store::Store adapter_programs;
  program_store::ProgramProfile adapter_profile;
  adapter_profile.id = "game";
  adapter_profile.enabled = true;
  adapter_programs.profiles.push_back(adapter_profile);
  auto adapter_pipeline = pipeline("adapter", NodeKind::StopLeigod);
  adapter_pipeline.trigger.kind = TriggerKind::ProcessStart;
  adapter_pipeline.trigger.program_id = "game";
  CHECK(trigger(adapter_pipeline, adapter_programs).accept == Accept::Queued,
        "adapter node queued");
  CHECK(wait_result(hwnd, msg, "adapter", result), "unsupported adapter reports result");
  CHECK(result.outcome.status == RunStatus::Failed && result.outcome.node_id == "node",
         "unsupported adapter identifies failed node");
  // 延迟期间停用已授权软件，旧的运行副本不能再启动它。
  program_store::Store programs;
  program_store::ProgramProfile profile;
  profile.id = "authorized";
  profile.enabled = true;
  programs.profiles.push_back(profile);
  auto delayed_start = pipeline("delayed-start", NodeKind::Delay, 1000);
  delayed_start.nodes.push_back({"start", NodeKind::StartProgram, 0, profile.id});
  sync_program_store(programs);
  CHECK(trigger(delayed_start, programs).accept == Accept::Queued, "authorized delayed start queued");
  programs.profiles[0].enabled = false;
  sync_program_store(programs);
  CHECK(wait_result(hwnd, msg, "delayed-start", result), "revoked authorization reports result");
  CHECK(result.outcome.status == RunStatus::Failed && result.outcome.node_id == "start" &&
        result.outcome.message == "软件配置已停用或不存在", "authorization checked at node execution");
  const auto before = steady_clock::now();
  stop();
  CHECK(steady_clock::now() - before < seconds(2), "stop interrupts delay");
  CHECK(!running("slow"), "stop clears active state");
  bool cancelled = false;
  while (take(result)) {
    if (result.pipeline_id == "slow" && result.kind == EventKind::Finished &&
        result.outcome.status == RunStatus::Cancelled) cancelled = true;
  }
  CHECK(cancelled, "stop preserves cancellation result for final UI drain");
  if (hwnd) DestroyWindow(hwnd);
  return g_fail != 0;
}
