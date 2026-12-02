#include <atomic>
#include <cstdio>
#include <set>
#include <string>
#include <vector>

#include "program_control.h"

namespace {

int g_fail = 0;

#define CHECK(condition, name)                                               \
  do {                                                                       \
    if (condition) {                                                         \
      std::printf("[PASS] %s\n", name);                                    \
    } else {                                                                 \
      std::printf("[FAIL] %s\n", name);                                    \
      ++g_fail;                                                              \
    }                                                                        \
  } while (0)

class FakeProcessApi final : public program_control::ProcessApi {
 public:
  std::vector<DWORD> managed_tree{101, 102};
  std::vector<DWORD> matched_processes{201};
  std::vector<DWORD> close_messages;
  std::vector<DWORD> terminated;
  // wait_for_exit 实际收到的等待集合：用于钉死「无窗口子进程不参与判定」。
  std::vector<DWORD> waited;
  // windowed_pids 的返回值（默认「目标都没有顶层窗口」→ 实现应保守回退为全量等待）。
  std::vector<DWORD> windowed;
  program_control::WaitOutcome outcome = program_control::WaitOutcome::TimedOut;
  std::set<DWORD> alive{101, 102};
  int find_matching_calls = 0;

  program_control::LaunchResult launch(const program_store::ProgramProfile&) override {
    return {true, 101, ""};
  }
  std::vector<DWORD> child_tree(DWORD) override { return managed_tree; }
  std::vector<DWORD> find_matching(const program_store::ProgramProfile&) override {
    ++find_matching_calls;
    return matched_processes;
  }
  std::vector<DWORD> windowed_pids(const std::vector<DWORD>&) override { return windowed; }
  void send_close_messages(const std::vector<DWORD>& pids) override {
    close_messages = pids;
  }
  bool is_alive(DWORD pid) override { return alive.find(pid) != alive.end(); }
  program_control::WaitOutcome wait_for_exit(const std::vector<DWORD>& pids, int,
                                             const std::atomic<bool>*) override {
    waited = pids;
    return outcome;
  }
  bool terminate(DWORD pid) override {
    terminated.push_back(pid);
    alive.erase(pid);
    return true;
  }
};

program_store::ProgramProfile sample_profile() {
  program_store::ProgramProfile profile;
  profile.id = "editor";
  profile.name = "Editor";
  profile.process_name = "editor.exe";
  profile.graceful_close_timeout_sec = 30;
  return profile;
}

std::vector<program_store::ManagedLaunch> managed_launches() {
  return {{"editor", 101, 0, "started"}};
}

void test_managed_pid_tree_precedes_fallback() {
  FakeProcessApi api;
  auto result = program_control::stop(api, sample_profile(), managed_launches());
  CHECK(result.target_pids == std::vector<DWORD>({101, 102}), "uses managed PID tree first");
  CHECK(api.find_matching_calls == 0, "does not fallback when managed tree exists");
  CHECK(api.close_messages == std::vector<DWORD>({101, 102}), "sends WM_CLOSE before waiting");
}

void test_force_policy_terminates_after_graceful_close() {
  FakeProcessApi api;
  auto profile = sample_profile();
  profile.force_terminate_after_close = true;
  const auto result = program_control::stop(api, profile, managed_launches());
  CHECK(result.mode == program_control::StopMode::Forced, "reports forced close mode");
  CHECK(api.terminated == std::vector<DWORD>({102, 101}), "terminates child before parent");
}

// 超时且未开启「允许强制关闭」时，进程其实还在运行：必须报 TimedOut，
// 不能沿用 Graceful —— 旧实现让 GUI 误弹「软件已关闭」。
void test_disabled_force_policy_reports_timed_out() {
  FakeProcessApi api;
  const auto result = program_control::stop(api, sample_profile(), managed_launches());
  CHECK(result.mode == program_control::StopMode::TimedOut, "reports timed out close mode");
  CHECK(api.terminated.empty(), "does not force terminate when disabled");
}

// 等待集合 = 根进程 ∪ 有顶层窗口的进程：无窗口的子进程（102）收不到 WM_CLOSE，
// 不该由它把「是否已关闭」拖满 30 秒超时。
void test_wait_set_keeps_roots_and_windowed_only() {
  FakeProcessApi api;
  api.windowed = {101};
  const auto result = program_control::stop(api, sample_profile(), managed_launches());
  CHECK(api.waited == std::vector<DWORD>({101}), "waits on roots and windowed targets only");
  CHECK(result.target_pids == std::vector<DWORD>({101, 102}),
        "still reports every target pid to the caller");
}

// 根进程即使没有顶层窗口也必须等：把无窗口的根从等待集合里剔除，等于
// 「进程还在跑却报已关闭」——正是本次要修的假成功。
void test_windowless_root_is_still_awaited() {
  FakeProcessApi api;
  api.windowed = {};
  api.outcome = program_control::WaitOutcome::Exited;
  const auto result = program_control::stop(api, sample_profile(), managed_launches());
  CHECK(api.waited == std::vector<DWORD>({101}), "waits for the root even without windows");
  CHECK(result.mode == program_control::StopMode::Graceful, "reports graceful close mode");
}

// 工作线程退出（abort）时必须放弃等待，且绝不能继续走强制结束分支：
// 用户关掉 hibernate-ctl 不该顺手杀掉它托管的软件。
void test_abort_reports_aborted_without_terminating() {
  FakeProcessApi api;
  api.outcome = program_control::WaitOutcome::Aborted;
  auto profile = sample_profile();
  profile.force_terminate_after_close = true;
  const auto result = program_control::stop(api, profile, managed_launches());
  CHECK(result.mode == program_control::StopMode::Aborted, "reports aborted close mode");
  CHECK(api.terminated.empty(), "does not force terminate after an aborted wait");
}

}  // namespace

int main() {
  test_managed_pid_tree_precedes_fallback();
  test_force_policy_terminates_after_graceful_close();
  test_disabled_force_policy_reports_timed_out();
  test_wait_set_keeps_roots_and_windowed_only();
  test_windowless_root_is_still_awaited();
  test_abort_reports_aborted_without_terminating();
  if (g_fail == 0) {
    std::printf("\nAll program control tests passed\n");
    return 0;
  }
  std::printf("\n%d program control tests failed\n", g_fail);
  return 1;
}
