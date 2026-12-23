#include "program_control.h"

#include <shellapi.h>
#include <tlhelp32.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <memory>
#include <set>
#include <thread>

namespace program_control {
namespace {

std::wstring command_line_for(const program_store::ProgramProfile& profile) {
  std::wstring command = L"\"" + profile.executable_path + L"\"";
  if (!profile.arguments.empty()) command += L" " + profile.arguments;
  return command;
}

bool path_name_matches(const std::wstring& executable_path, const std::string& process_name) {
  const auto name = std::filesystem::path(executable_path).filename().wstring();
  if (process_name.empty()) return !name.empty();
  const int wide_length = MultiByteToWideChar(CP_UTF8, 0, process_name.c_str(), -1, nullptr, 0);
  if (wide_length <= 1) return false;
  std::vector<wchar_t> buffer(static_cast<size_t>(wide_length));
  MultiByteToWideChar(CP_UTF8, 0, process_name.c_str(), -1, buffer.data(), wide_length);
  const std::wstring expected(buffer.data());
  return _wcsicmp(name.c_str(), expected.c_str()) == 0;
}

struct WindowSearch {
  const std::set<DWORD>& pids;
  const std::wstring& title;
  std::vector<HWND> windows;
};

BOOL CALLBACK find_windows_callback(HWND window, LPARAM raw_context) {
  auto& context = *reinterpret_cast<WindowSearch*>(raw_context);
  DWORD pid = 0;
  GetWindowThreadProcessId(window, &pid);
  if (context.pids.find(pid) == context.pids.end()) return TRUE;
  if (!context.title.empty()) {
    wchar_t actual[512] = {0};
    GetWindowTextW(window, actual, static_cast<int>(std::size(actual)));
    if (std::wstring(actual).find(context.title) == std::wstring::npos) return TRUE;
  }
  context.windows.push_back(window);
  return TRUE;
}

// 目标 PID 集合的顶层窗口。title 非空时按标题子串过滤。
// 三个入口（find_matching / send_close_messages / windowed_pids）共用同一次枚举规则，
// 避免「发消息用的窗口集合」与「判定用的窗口集合」出现两套标准。
std::vector<HWND> windows_of(const std::set<DWORD>& pids, const std::wstring& title) {
  WindowSearch context{pids, title, {}};
  EnumWindows(find_windows_callback, reinterpret_cast<LPARAM>(&context));
  return context.windows;
}

std::vector<DWORD> matching_roots(const program_store::ProgramProfile& profile) {
  std::vector<DWORD> result;
  std::string process_name = profile.process_name;
  if (process_name.empty()) {
    process_name = std::filesystem::path(profile.executable_path).filename().u8string();
  }
  HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snapshot == INVALID_HANDLE_VALUE) return result;
  PROCESSENTRY32W entry{};
  entry.dwSize = sizeof(entry);
  if (Process32FirstW(snapshot, &entry)) {
    do {
      if (path_name_matches(entry.szExeFile, process_name)) result.push_back(entry.th32ProcessID);
    } while (Process32NextW(snapshot, &entry));
  }
  CloseHandle(snapshot);
  return result;
}

}  // namespace

LaunchResult WindowsProcessApi::launch(const program_store::ProgramProfile& profile) {
  if (profile.elevate) {
    SHELLEXECUTEINFOW execute{};
    execute.cbSize = sizeof(execute);
    execute.fMask = SEE_MASK_NOCLOSEPROCESS;
    execute.lpVerb = L"runas";
    execute.lpFile = profile.executable_path.c_str();
    execute.lpParameters = profile.arguments.empty() ? nullptr : profile.arguments.c_str();
    execute.lpDirectory = profile.working_directory.empty() ? nullptr : profile.working_directory.c_str();
    execute.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&execute)) return {false, 0, "elevated launch failed"};
    const DWORD pid = execute.hProcess ? GetProcessId(execute.hProcess) : 0;
    if (execute.hProcess) CloseHandle(execute.hProcess);
    return {pid != 0, pid, pid == 0 ? "elevated launch did not return a PID" : "started"};
  }

  std::wstring command = command_line_for(profile);
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  PROCESS_INFORMATION process{};
  if (!CreateProcessW(profile.executable_path.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr,
                      profile.working_directory.empty() ? nullptr : profile.working_directory.c_str(),
                      &startup, &process)) {
    return {false, 0, "process launch failed"};
  }
  CloseHandle(process.hThread);
  CloseHandle(process.hProcess);
  return {true, process.dwProcessId, "started"};
}

std::vector<DWORD> WindowsProcessApi::child_tree(DWORD root_pid) {
  std::vector<PROCESSENTRY32W> entries;
  HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snapshot == INVALID_HANDLE_VALUE) return {};
  PROCESSENTRY32W entry{};
  entry.dwSize = sizeof(entry);
  if (Process32FirstW(snapshot, &entry)) {
    do { entries.push_back(entry); } while (Process32NextW(snapshot, &entry));
  }
  CloseHandle(snapshot);

  std::vector<DWORD> result{root_pid};
  for (size_t index = 0; index < result.size(); ++index) {
    for (const auto& candidate : entries) {
      if (candidate.th32ParentProcessID == result[index] &&
          std::find(result.begin(), result.end(), candidate.th32ProcessID) == result.end()) {
        result.push_back(candidate.th32ProcessID);
      }
    }
  }
  return result;
}

std::vector<DWORD> WindowsProcessApi::find_matching(const program_store::ProgramProfile& profile) {
  std::vector<DWORD> roots = matching_roots(profile);
  if (profile.window_title.empty()) return roots;
  std::set<DWORD> root_set(roots.begin(), roots.end());
  std::set<DWORD> matched;
  for (HWND window : windows_of(root_set, profile.window_title)) {
    DWORD pid = 0;
    GetWindowThreadProcessId(window, &pid);
    matched.insert(pid);
  }
  return {matched.begin(), matched.end()};
}

std::vector<DWORD> WindowsProcessApi::find_processes(
    const program_store::ProgramProfile& profile) {
  return matching_roots(profile);
}

std::optional<std::vector<bool>> WindowsProcessApi::observe_processes(
    const std::vector<program_store::ProgramProfile>& profiles) {
  std::vector<bool> alive(profiles.size(), false);
  if (profiles.empty()) return alive;
  struct IgnoreCase {
    bool operator()(const std::wstring& a, const std::wstring& b) const {
      return _wcsicmp(a.c_str(), b.c_str()) < 0;
    }
  };
  // 目标名只转换一次；不再对每个系统进程重复构造 filesystem::path / 转 UTF-8。
  std::vector<std::wstring> expected;
  expected.reserve(profiles.size());
  for (const auto& profile : profiles) {
    if (profile.process_name.empty()) {
      expected.push_back(std::filesystem::path(profile.executable_path).filename().wstring());
      continue;
    }
    const int length = MultiByteToWideChar(CP_UTF8, 0, profile.process_name.c_str(), -1, nullptr, 0);
    std::wstring name(length > 1 ? static_cast<std::size_t>(length) : 0, L'\0');
    if (!name.empty()) {
      MultiByteToWideChar(CP_UTF8, 0, profile.process_name.c_str(), -1, name.data(), length);
      name.pop_back();
    }
    expected.push_back(std::move(name));
  }
  struct CloseSnapshot {
    void operator()(void* handle) const { CloseHandle(handle); }
  };
  const HANDLE raw = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (raw == INVALID_HANDLE_VALUE) return std::nullopt;
  const std::unique_ptr<void, CloseSnapshot> snapshot(raw);
  PROCESSENTRY32W entry{};
  entry.dwSize = sizeof(entry);
  if (!Process32FirstW(snapshot.get(), &entry)) return std::nullopt;
  std::set<std::wstring, IgnoreCase> running_names;
  do {
    running_names.emplace(entry.szExeFile);
  } while (Process32NextW(snapshot.get(), &entry));
  if (GetLastError() != ERROR_NO_MORE_FILES) return std::nullopt;
  for (std::size_t i = 0; i < expected.size(); ++i) {
    alive[i] = !expected[i].empty() && running_names.find(expected[i]) != running_names.end();
  }
  return alive;
}

std::vector<DWORD> WindowsProcessApi::windowed_pids(const std::vector<DWORD>& pids) {
  std::set<DWORD> pid_set(pids.begin(), pids.end());
  const std::wstring no_title;
  std::set<DWORD> matched;
  for (HWND window : windows_of(pid_set, no_title)) {
    DWORD pid = 0;
    GetWindowThreadProcessId(window, &pid);
    matched.insert(pid);
  }
  return {matched.begin(), matched.end()};
}

void WindowsProcessApi::send_close_messages(const std::vector<DWORD>& pids) {
  std::set<DWORD> pid_set(pids.begin(), pids.end());
  const std::wstring no_title;
  for (HWND window : windows_of(pid_set, no_title)) PostMessageW(window, WM_CLOSE, 0, 0);
}

bool WindowsProcessApi::is_alive(DWORD pid) {
  HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, pid);
  if (!process) return false;
  const bool alive = WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
  CloseHandle(process);
  return alive;
}

WaitOutcome WindowsProcessApi::wait_for_exit(const std::vector<DWORD>& pids, int timeout_sec,
                                             const std::atomic<bool>* abort) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeout_sec);
  do {
    if (abort && abort->load(std::memory_order_relaxed)) return WaitOutcome::Aborted;
    bool any_alive = false;
    for (DWORD pid : pids) any_alive = any_alive || is_alive(pid);
    if (!any_alive) return WaitOutcome::Exited;
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
  } while (std::chrono::steady_clock::now() < deadline);
  return WaitOutcome::TimedOut;
}

bool WindowsProcessApi::terminate(DWORD pid) {
  HANDLE process = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid);
  if (!process) return false;
  const bool terminated = TerminateProcess(process, 1) != FALSE;
  CloseHandle(process);
  return terminated;
}

StopResult stop(ProcessApi& api, const program_store::ProgramProfile& profile,
                const std::vector<program_store::ManagedLaunch>& launches,
                const std::atomic<bool>* abort) {
  std::vector<DWORD> roots;
  std::vector<DWORD> targets;
  for (const auto& launch : launches) {
    if (launch.program_id != profile.id || !api.is_alive(launch.root_pid)) continue;
    roots.push_back(launch.root_pid);
    const auto tree = api.child_tree(launch.root_pid);
    targets.insert(targets.end(), tree.begin(), tree.end());
  }
  std::sort(targets.begin(), targets.end());
  targets.erase(std::unique(targets.begin(), targets.end()), targets.end());
  if (targets.empty()) {
    targets = api.find_matching(profile);
    roots = targets;  // 回退路径下按进程名匹配到的本身就是根进程
  }
  std::sort(roots.begin(), roots.end());
  roots.erase(std::unique(roots.begin(), roots.end()), roots.end());
  if (targets.empty()) return {StopMode::None, {}, "no matching process"};

  api.send_close_messages(targets);

  // 等待集合收窄为「根进程 ∪ 有顶层窗口的目标进程」：无窗口的后台子进程既收不到
  // WM_CLOSE，也不该由它决定「软件是否已关闭」—— 否则浏览器 / Electron 这类软件
  // 关闭主窗口后残留的辅助进程会把等待拖满整个关闭超时（默认 30s），
  // 表现为「点了关闭后窗口长时间无响应」（本次修复的缺陷）。
  //
  // 根进程一律保留：它退出才是「软件已关闭」的最强信号。无窗口的根进程确实收不到
  // WM_CLOSE，于是必然走到超时 —— 但那正是实情（没关掉），不能为了「看起来成功」
  // 把它从等待集合里剔除。
  // 不变式：roots ⊆ targets 且此处 targets 非空，因此等待集合不会为空。
  std::vector<DWORD> wait_pids = api.windowed_pids(targets);
  wait_pids.insert(wait_pids.end(), roots.begin(), roots.end());
  std::sort(wait_pids.begin(), wait_pids.end());
  wait_pids.erase(std::unique(wait_pids.begin(), wait_pids.end()), wait_pids.end());

  switch (api.wait_for_exit(wait_pids, profile.graceful_close_timeout_sec, abort)) {
    case WaitOutcome::Exited: return {StopMode::Graceful, targets, "closed gracefully"};
    case WaitOutcome::Aborted: return {StopMode::Aborted, targets, "close wait aborted"};
    case WaitOutcome::TimedOut: break;
  }
  // 超时且未允许强制关闭：如实上报「仍在运行」。旧实现返回 Graceful，
  // 让上层把「没关掉」当成功播报（GUI 弹「软件已关闭」）。强制结束仍作用于全量目标。
  if (!profile.force_terminate_after_close) {
    return {StopMode::TimedOut, targets, "graceful close timed out"};
  }

  for (auto it = targets.rbegin(); it != targets.rend(); ++it) {
    if (api.is_alive(*it)) api.terminate(*it);
  }
  return {StopMode::Forced, targets, "terminated after graceful timeout"};
}

}  // namespace program_control
