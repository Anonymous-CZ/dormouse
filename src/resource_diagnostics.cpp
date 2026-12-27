// 运行时资源诊断实现。默认关闭，只有 --debug-resource 启用时才创建 worker。
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include "resource_diagnostics.h"

#include <windows.h>
#include <psapi.h>
#include <tlhelp32.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <string>
#include <thread>

#include "config_store.h"

namespace resource_diagnostics {

namespace {

uint64_t filetime_ticks(const FILETIME& value) {
  ULARGE_INTEGER n{};
  n.LowPart = value.dwLowDateTime;
  n.HighPart = value.dwHighDateTime;
  return n.QuadPart;
}

bool process_times(FILETIME& kernel, FILETIME& user) {
  FILETIME created{}, exited{};
  return ::GetProcessTimes(::GetCurrentProcess(), &created, &exited, &kernel, &user) != 0;
}

DWORD thread_count() {
  DWORD count = 0;
  HANDLE snapshot = ::CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
  if (snapshot == INVALID_HANDLE_VALUE) return 0;
  THREADENTRY32 entry{};
  entry.dwSize = sizeof(entry);
  if (::Thread32First(snapshot, &entry)) {
    const DWORD pid = ::GetCurrentProcessId();
    do {
      if (entry.th32OwnerProcessID == pid) ++count;
    } while (::Thread32Next(snapshot, &entry));
  }
  ::CloseHandle(snapshot);
  return count;
}

void append_header_if_needed(const std::wstring& path) {
  if (::GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) return;
  FILE* file = nullptr;
  if (_wfopen_s(&file, path.c_str(), L"wb") != 0 || file == nullptr) return;
  std::fputs("timestamp,elapsed_ms,cpu_percent,working_set_kib,private_usage_kib,commit_kib,"
             "threads,handles,gdi_objects,user_objects,io_write_bytes,status\r\n",
             file);
  std::fclose(file);
}

void append_sample(const std::wstring& path, const FILETIME& previous_kernel,
                   const FILETIME& previous_user, int interval_sec, int64_t elapsed_ms) {
  FILETIME kernel{}, user{};
  PROCESS_MEMORY_COUNTERS_EX memory{};
  memory.cb = sizeof(memory);
  DWORD handles = 0;
  IO_COUNTERS io{};
  const bool ok = process_times(kernel, user) &&
                  ::GetProcessMemoryInfo(
                      ::GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&memory),
                      sizeof(memory)) != 0 &&
                  ::GetProcessHandleCount(::GetCurrentProcess(), &handles) != 0 &&
                  ::GetProcessIoCounters(::GetCurrentProcess(), &io) != 0;
  if (!ok) return;

  SYSTEMTIME now{};
  ::GetLocalTime(&now);
  const uint64_t cpu_ticks = (filetime_ticks(kernel) - filetime_ticks(previous_kernel)) +
                             (filetime_ticks(user) - filetime_ticks(previous_user));
  const double cpu = static_cast<double>(cpu_ticks) /
                     (static_cast<double>(interval_sec) * 10000000.0) * 100.0;
  FILE* file = nullptr;
  if (_wfopen_s(&file, path.c_str(), L"ab") != 0 || file == nullptr) return;
  std::fprintf(file,
               "%04u-%02u-%02u %02u:%02u:%02u.%03u,%lld,%.3f,%llu,%llu,%llu,%lu,%lu,%lu,%lu,%llu,ok\r\n",
               now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond,
               now.wMilliseconds, static_cast<long long>(elapsed_ms), cpu,
               static_cast<unsigned long long>(memory.WorkingSetSize / 1024),
               static_cast<unsigned long long>(memory.PrivateUsage / 1024),
               static_cast<unsigned long long>(memory.PagefileUsage / 1024),
               static_cast<unsigned long>(thread_count()), static_cast<unsigned long>(handles),
               static_cast<unsigned long>(::GetGuiResources(::GetCurrentProcess(), GR_GDIOBJECTS)),
               static_cast<unsigned long>(::GetGuiResources(::GetCurrentProcess(), GR_USEROBJECTS)),
               static_cast<unsigned long long>(io.WriteTransferCount));
  std::fclose(file);
}

}  // namespace

struct Sampler::Impl {
  explicit Impl(int interval_sec) : interval_sec(std::max(1, interval_sec)) {
    path = config_store::data_file_path(L"resource_diagnostics.csv");
    if (!path.empty()) append_header_if_needed(path);
    worker = std::thread([this] { run(); });
  }

  ~Impl() {
    stopping.store(true, std::memory_order_release);
    if (worker.joinable()) worker.join();
  }

  void run() {
    FILETIME previous_kernel{}, previous_user{};
    if (!process_times(previous_kernel, previous_user)) return;
    const auto started = std::chrono::steady_clock::now();
    while (!stopping.load(std::memory_order_acquire)) {
      for (int i = 0; i < interval_sec * 10 && !stopping.load(std::memory_order_acquire); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
      }
      if (stopping.load(std::memory_order_acquire)) break;
      const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - started)
                               .count();
      append_sample(path, previous_kernel, previous_user, interval_sec, elapsed);
      process_times(previous_kernel, previous_user);
    }
  }

  int interval_sec = 5;
  std::wstring path;
  std::atomic<bool> stopping{false};
  std::thread worker;
};

Sampler::Sampler(int interval_sec) : impl_(std::make_unique<Impl>(interval_sec)) {}
Sampler::~Sampler() = default;

std::unique_ptr<Sampler> start(int interval_sec) {
  if (interval_sec <= 0) return nullptr;
  return std::unique_ptr<Sampler>(new Sampler(interval_sec));
}

}  // namespace resource_diagnostics
