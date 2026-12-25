// dormouse 资源基线采样器。
// 防止只看一次任务管理器读数就判断优化有效：按固定间隔输出 CSV，记录进程 CPU、
// 私有工作集、提交内存、线程数、句柄数、GDI/USER 对象与磁盘写入字节。工具只读
// 目标进程，不修改其状态；CSV 字段是阶段 0 对照表的最小可复盘集。
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <psapi.h>
#include <tlhelp32.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cwchar>
#include <string>
#include <thread>
#include <vector>

namespace {

struct Sample {
  FILETIME kernel{};
  FILETIME user{};
};

uint64_t filetime_ticks(const FILETIME& value) {
  ULARGE_INTEGER n{};
  n.LowPart = value.dwLowDateTime;
  n.HighPart = value.dwHighDateTime;
  return n.QuadPart;
}

bool process_sample(HANDLE process, Sample& out) {
  FILETIME created{}, exited{}, kernel{}, user{};
  if (!GetProcessTimes(process, &created, &exited, &kernel, &user)) return false;
  out.kernel = kernel;
  out.user = user;
  return true;
}

void print_sample(HANDLE process, DWORD pid, const Sample& previous, int interval_ms,
                  int64_t elapsed_ms) {
  Sample current{};
  PROCESS_MEMORY_COUNTERS_EX memory{};
  memory.cb = sizeof(memory);
  DWORD threads = 0;
  DWORD handles = 0;
  DWORD gdi_objects = 0;
  DWORD user_objects = 0;
  uint64_t io_write_bytes = 0;
  if (!process_sample(process, current) ||
      !GetProcessMemoryInfo(process, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&memory),
                            sizeof(memory)) ||
      !GetProcessHandleCount(process, &handles)) {
    std::printf("%ld,%lu,,,,,,,,0,error\n", static_cast<long>(elapsed_ms),
                static_cast<unsigned long>(pid));
    return;
  }
  DWORD process_id = GetProcessId(process);
  HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
  if (snapshot != INVALID_HANDLE_VALUE) {
    THREADENTRY32 entry{};
    entry.dwSize = sizeof(entry);
    if (Thread32First(snapshot, &entry)) {
      do {
        if (entry.th32OwnerProcessID == process_id) ++threads;
      } while (Thread32Next(snapshot, &entry));
    }
  CloseHandle(snapshot);
  gdi_objects = GetGuiResources(process, GR_GDIOBJECTS);
  user_objects = GetGuiResources(process, GR_USEROBJECTS);
  IO_COUNTERS io{};
  if (GetProcessIoCounters(process, &io)) io_write_bytes = io.WriteTransferCount;
  }
  const uint64_t cpu_ticks = (filetime_ticks(current.kernel) - filetime_ticks(previous.kernel)) +
                             (filetime_ticks(current.user) - filetime_ticks(previous.user));
  const double cpu = static_cast<double>(cpu_ticks) / (static_cast<double>(interval_ms) * 10000.0) *
                     100.0;
  std::printf("%ld,%lu,%.3f,%llu,%llu,%llu,%llu,%llu,%llu,%llu,ok\n",
              static_cast<long>(elapsed_ms),
              static_cast<unsigned long>(pid), cpu,
              static_cast<unsigned long long>(memory.WorkingSetSize / 1024),
              static_cast<unsigned long long>(memory.PrivateUsage / 1024),
              static_cast<unsigned long long>(threads),
              static_cast<unsigned long long>(handles),
              static_cast<unsigned long long>(gdi_objects),
              static_cast<unsigned long long>(user_objects),
              static_cast<unsigned long long>(io_write_bytes));
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  const wchar_t* name = argc > 1 ? argv[1] : L"dormouse.exe";
  const int interval_ms = argc > 2 ? std::max(100, _wtoi(argv[2])) : 1000;
  const int duration_sec = argc > 3 ? std::max(1, _wtoi(argv[3])) : 60;
  DWORD pid = 0;
  if (argc > 1 && name[0] >= L'0' && name[0] <= L'9') {
    pid = static_cast<DWORD>(_wtoi(name));
  }
  std::vector<DWORD> pids(4096);
  DWORD bytes = 0;
  if (pid == 0 && EnumProcesses(pids.data(), static_cast<DWORD>(pids.size() * sizeof(DWORD)), &bytes)) {
    const DWORD count = std::min<DWORD>(bytes / sizeof(DWORD), static_cast<DWORD>(pids.size()));
    for (DWORD i = 0; i < count; ++i) {
      HANDLE candidate = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ, FALSE,
                                     pids[i]);
      if (!candidate) continue;
      wchar_t image[MAX_PATH] = {0};
      DWORD length = MAX_PATH;
      if (QueryFullProcessImageNameW(candidate, 0, image, &length)) {
        const wchar_t* slash = std::wcsrchr(image, L'\\');
        if (_wcsicmp(slash ? slash + 1 : image, name) == 0) {
          pid = pids[i];
          CloseHandle(candidate);
          break;
        }
      }
      CloseHandle(candidate);
    }
  }
  if (pid == 0) {
    std::fwprintf(stderr, L"找不到进程：%ls\n", name);
    return 2;
  }
  HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ, FALSE, pid);
  if (!process) {
    std::fprintf(stderr, "OpenProcess(%lu) failed: %lu\n", static_cast<unsigned long>(pid),
                 static_cast<unsigned long>(GetLastError()));
    return 3;
  }
  Sample previous{};
  if (!process_sample(process, previous)) {
    CloseHandle(process);
    return 4;
  }
  std::printf(
      "elapsed_ms,pid,cpu_percent,working_set_kib,private_usage_kib,threads,handles,"
      "gdi_objects,user_objects,io_write_bytes,status\n");
  const auto started = std::chrono::steady_clock::now();
  const int count = std::max(1, duration_sec * 1000 / interval_ms);
  for (int i = 0; i < count; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(interval_ms));
    const int64_t elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                              started)
            .count();
    print_sample(process, pid, previous, interval_ms, elapsed_ms);
    if (!process_sample(process, previous)) break;
  }
  CloseHandle(process);
  return 0;
}
