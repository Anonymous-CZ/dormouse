// Windows 电源 API 手工 FFI 实现。
// 通过 #pragma comment(lib) 静态链接系统 DLL：powrprof / kernel32。
#include "power.h"

#include <windows.h>
#include <powrprof.h>

#include <atomic>
#include <stdexcept>
#include <string>
#include <vector>

#pragma comment(lib, "powrprof.lib")
#pragma comment(lib, "kernel32.lib")

namespace power {

namespace {

// 本线程是否已挂着 ES_SYSTEM_REQUIRED。仅用于让 set_keep_awake 幂等（避免每拍都往内核
// 丢一次执行状态请求），不作外部可观测状态。用原子量而不是裸 bool：约定只由调度线程调用，
// 但万一将来被别的线程调到也不会构成数据竞争。
std::atomic<bool> g_keep_awake{false};

// 锁屏干跑开关（进程级）。只由 main.cpp 的调试开关写，UI 线程读。
std::atomic<bool> g_lock_dry_run{false};

// 起一个 powercfg 子进程并抓回 stdout（与 display::diagnose_power 同款实现）。
// 刻意不跨层复用 display.cpp 的那份：display 是上层能力模块，power 层反向依赖它会绕成环。
// 命令行必须传可写缓冲区：CreateProcessW 允许原地改写 lpCommandLine。
std::string run_powercfg_capture(const wchar_t* args) {
  std::string buf;
  std::wstring cmd = L"powercfg.exe ";
  cmd += args;
  std::vector<wchar_t> mutable_cmd(cmd.begin(), cmd.end());
  mutable_cmd.push_back(L'\0');

  SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
  HANDLE out_r = nullptr;
  HANDLE out_w = nullptr;
  if (!CreatePipe(&out_r, &out_w, &sa, 0)) return buf;

  STARTUPINFOW si{sizeof(si)};
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdOutput = out_w;
  si.hStdError = out_w;  // 失败原因（如权限不足）也一并抓回来，便于上层报「没读到」
  si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);

  PROCESS_INFORMATION pi{};
  if (CreateProcessW(nullptr, mutable_cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                     nullptr, nullptr, &si, &pi)) {
    CloseHandle(out_w);
    char chunk[1024];
    DWORD read = 0;
    while (ReadFile(out_r, chunk, sizeof(chunk), &read, nullptr) && read > 0) {
      buf.append(chunk, read);
    }
    // 子进程结束即关闭写端，ReadFile 会读到 EOF；这里的等待只是兜底防挂死。
    WaitForSingleObject(pi.hProcess, 5000);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
  } else {
    CloseHandle(out_w);
  }
  CloseHandle(out_r);
  return buf;
}

}  // namespace

int64_t now_epoch_ms() {
  FILETIME ft;
  GetSystemTimeAsFileTime(&ft);
  // FILETIME 为自 1601-01-01 的 100ns 间隔；UNIX epoch 偏移 116444736000000000
  constexpr int64_t kUnixEpochOffset100ns = 116444736000000000LL;
  int64_t t = ((static_cast<int64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime);
  return (t - kUnixEpochOffset100ns) / 10000;
}

int64_t local_offset_ms() {
  SYSTEMTIME lt{};
  SYSTEMTIME st{};
  FILETIME fl{};
  FILETIME fs{};
  GetLocalTime(&lt);
  GetSystemTime(&st);
  SystemTimeToFileTime(&lt, &fl);
  SystemTimeToFileTime(&st, &fs);
  int64_t local = (static_cast<int64_t>(fl.dwHighDateTime) << 32) | fl.dwLowDateTime;
  int64_t utc = (static_cast<int64_t>(fs.dwHighDateTime) << 32) | fs.dwLowDateTime;
  return (local - utc) / 10000;
}

bool hibernate_allowed() { return IsPwrHibernateAllowed() != FALSE; }

unsigned char ac_line_status() {
  SYSTEM_POWER_STATUS st{};
  if (!GetSystemPowerStatus(&st)) return 255;  // 255 = unknown，与 ACLineStatus 的未知值同义
  return st.ACLineStatus;
}

std::string query_rtc_wake_setting() {
  // 只查这一个设置：输出短、字段固定（AC 索引在前、DC 在后），解析见 wake_policy::parse_query。
  return run_powercfg_capture(L"/q SCHEME_CURRENT SUB_SLEEP RTCWAKE");
}

void hibernate() {
  // Hibernate=TRUE, ForceCritical=FALSE(优雅), DisableWakeEvent=FALSE(允许唤醒事件)
  SetSuspendState(TRUE, FALSE, FALSE);
}

void sleep() { SetSuspendState(FALSE, FALSE, FALSE); }

int64_t arm_wake_timer(int64_t due_epoch_ms) {
  // CREATE_WAITABLE_TIMER_MANUAL_RESET = 0x00000001（手动复位，触发后保持 signaled，
  // 「是否已触发」正是靠它查询 —— 见 wake_timer_signaled）。
  //
  // 请求的访问权限必须同时含 TIMER_MODIFY_STATE（SetWaitableTimer 所需）与 SYNCHRONIZE
  // （WaitForSingleObject 所需）。**只给 TIMER_MODIFY_STATE 会让唤醒定时器照常工作，但
  // 任何等待/查询都直接 WAIT_FAILED** —— 症状是「定时唤醒正常、保持清醒永不生效」，
  // 2026-09 的 test_power_win 正是这么抓到的。
  constexpr DWORD kTimerAccess = TIMER_MODIFY_STATE | SYNCHRONIZE;
  HANDLE h = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_MANUAL_RESET,
                                    kTimerAccess);
  if (h == nullptr) {
    throw std::runtime_error("CreateWaitableTimerExW 失败");
  }
  // 相对到期时间：负的 100ns 间隔
  int64_t rel_ms = due_epoch_ms - now_epoch_ms();
  LARGE_INTEGER due_time;
  due_time.QuadPart = -rel_ms * 10000;
  BOOL ok = SetWaitableTimer(h, &due_time, 0, nullptr, nullptr, TRUE);
  if (ok == FALSE) {
    CloseHandle(h);
    throw std::runtime_error("SetWaitableTimer 失败（可能无唤醒权限）");
  }
  return static_cast<int64_t>(reinterpret_cast<uintptr_t>(h));
}

void release_wake_timer(int64_t handle) {
  HANDLE h = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(handle));
  if (h != nullptr) {
    CancelWaitableTimer(h);
    CloseHandle(h);
  }
}

bool wake_timer_signaled(int64_t handle) {
  HANDLE h = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(handle));
  if (h == nullptr) {
    return false;
  }
  // 超时 0 = 纯查询，不阻塞：调度 tick 每 500ms 调一次，绝不能在这里等。
  return WaitForSingleObject(h, 0) == WAIT_OBJECT_0;
}

bool set_keep_awake(bool on) {
  if (on == g_keep_awake.load(std::memory_order_relaxed)) {
    return true;  // 已是目标态：重复调用不该再动内核状态
  }
  // on  ：ES_CONTINUOUS | ES_SYSTEM_REQUIRED —— 持续保持「系统必需」，空闲也不睡；
  // off ：仅 ES_CONTINUOUS —— 清除本线程的请求，交还系统原有电源策略。
  // （不加 ES_DISPLAY_REQUIRED：显示器仍按原设置自动关闭。）
  const EXECUTION_STATE state =
      on ? static_cast<EXECUTION_STATE>(ES_CONTINUOUS | ES_SYSTEM_REQUIRED) : ES_CONTINUOUS;
  if (SetThreadExecutionState(state) == 0) {
    return false;  // 调用失败：不改本地位，下次 tick 会重试
  }
  g_keep_awake.store(on, std::memory_order_relaxed);
  return true;
}

bool keep_awake_requested() {
  return g_keep_awake.load(std::memory_order_relaxed);
}

void set_lock_dry_run(bool on) { g_lock_dry_run.store(on, std::memory_order_relaxed); }

bool lock_dry_run() { return g_lock_dry_run.load(std::memory_order_relaxed); }

bool lock_workstation() {
  if (lock_dry_run()) return true;  // 干跑：只回成功，不真的锁屏
  return LockWorkStation() != FALSE;
}

}  // namespace power
