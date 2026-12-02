#pragma once

#include <windows.h>

#include <atomic>
#include <string>
#include <vector>

#include "program_store.h"

namespace program_control {

// 停止结果分类。TimedOut 与 Graceful 必须分开：前者是「已发出关闭请求但进程仍在运行」，
// 旧实现把两者都报成 Graceful，于是 GUI 会误弹「软件已关闭」（用户看到的假成功）。
// Aborted 只用于「工作线程收到退出信号、主动放弃等待」，不代表任何关闭结论。
enum class StopMode { None, Graceful, Forced, TimedOut, Aborted };

// 等待退出轮询的三态结果：只有 Exited 表示目标确实都退出了。
// Aborted 与 TimedOut 必须区分 —— 前者不能在强制结束分支里被当成超时处理，
// 否则用户关掉 hibernate-ctl 时会顺手强杀它托管的软件。
enum class WaitOutcome { Exited, TimedOut, Aborted };

struct LaunchResult {
  bool ok = false;
  DWORD pid = 0;
  std::string message;
};

struct StopResult {
  StopMode mode = StopMode::None;
  std::vector<DWORD> target_pids;
  std::string message;
};

class ProcessApi {
 public:
  virtual ~ProcessApi() = default;
  virtual LaunchResult launch(const program_store::ProgramProfile& profile) = 0;
  virtual std::vector<DWORD> child_tree(DWORD root_pid) = 0;
  virtual std::vector<DWORD> find_matching(const program_store::ProgramProfile& profile) = 0;
  // 目标进程中「拥有顶层窗口」的那些。只有它们收得到 WM_CLOSE，
  // 因此只有它们值得纳入「软件是否已关闭」的等待集合：无窗口的后台子进程
  // （浏览器 / Electron 的辅助进程）会把判等拖满整个关闭超时。
  virtual std::vector<DWORD> windowed_pids(const std::vector<DWORD>& pids) = 0;
  virtual void send_close_messages(const std::vector<DWORD>& pids) = 0;
  virtual bool is_alive(DWORD pid) = 0;
  // abort 非空时在每个轮询间隙检查，置位即返回 Aborted（把最长 30s 的等待切成 ≤250ms）。
  // 同步调用方（云端指令 / 定时规则 / 电源动作前关闭）传 nullptr，行为与从前一致。
  virtual WaitOutcome wait_for_exit(const std::vector<DWORD>& pids, int timeout_sec,
                                    const std::atomic<bool>* abort = nullptr) = 0;
  virtual bool terminate(DWORD pid) = 0;
};

class WindowsProcessApi final : public ProcessApi {
 public:
  LaunchResult launch(const program_store::ProgramProfile& profile) override;
  std::vector<DWORD> child_tree(DWORD root_pid) override;
  std::vector<DWORD> find_matching(const program_store::ProgramProfile& profile) override;
  std::vector<DWORD> windowed_pids(const std::vector<DWORD>& pids) override;
  void send_close_messages(const std::vector<DWORD>& pids) override;
  bool is_alive(DWORD pid) override;
  WaitOutcome wait_for_exit(const std::vector<DWORD>& pids, int timeout_sec,
                            const std::atomic<bool>* abort = nullptr) override;
  bool terminate(DWORD pid) override;
};

StopResult stop(ProcessApi& api, const program_store::ProgramProfile& profile,
                const std::vector<program_store::ManagedLaunch>& launches,
                const std::atomic<bool>* abort = nullptr);

}  // namespace program_control
