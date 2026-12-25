// 内置性能基线采样实现。字段与写入格式见 profiler.h。
#include "gui/profiler.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <string>

#include "config_store.h"

namespace gui::profiler {
namespace {

// 0 = 未初始化（还没读环境变量），1 = 关闭，2 = 开启。单原子量避免每次采样
// 都要先读 initialized 再读 enabled。
std::atomic<int> g_state{0};
std::mutex g_stats_mutex;

std::uint64_t g_start_ticks = 0;
std::uint64_t g_last_flush_ticks = 0;
std::uint64_t g_page_request_ticks = 0;
int g_last_painted_page = 0;  // Page::Home

std::uint64_t g_frame_count = 0;
std::uint64_t g_frame_sum_us = 0;
std::uint64_t g_frame_max_us = 0;
std::uint64_t g_page_switch_count = 0;
std::uint64_t g_page_switch_sum_us = 0;
std::uint64_t g_page_switch_max_us = 0;

std::atomic<std::uint64_t> g_text_count{0};
std::atomic<std::uint64_t> g_text_sum_us{0};

std::uint64_t qpc_ticks() {
  LARGE_INTEGER value{};
  ::QueryPerformanceCounter(&value);
  return static_cast<std::uint64_t>(value.QuadPart);
}

std::uint64_t qpc_frequency() {
  static const std::uint64_t frequency = [] {
    LARGE_INTEGER value{};
    ::QueryPerformanceFrequency(&value);
    return static_cast<std::uint64_t>(value.QuadPart > 0 ? value.QuadPart : 1);
  }();
  return frequency;
}

std::uint64_t ticks_to_us(std::uint64_t ticks) {
  return static_cast<std::uint64_t>(
      static_cast<long double>(ticks) * 1000000.0L / static_cast<long double>(qpc_frequency()));
}

std::wstring profile_path() {
  const char* custom = std::getenv("DORMOUSE_PROFILE_PATH");
  if (custom != nullptr && custom[0] != '\0') {
    const int length = ::MultiByteToWideChar(CP_UTF8, 0, custom, -1, nullptr, 0);
    if (length > 1) {
      std::wstring path(static_cast<std::size_t>(length - 1), L'\0');
      ::MultiByteToWideChar(CP_UTF8, 0, custom, -1, &path[0], length);
      return path;
    }
  }
  return config_store::data_file_path(L"profile.csv");
}

void report_file_error(const wchar_t* action, const std::wstring& path, DWORD error) {
  wchar_t message[512] = {0};
  std::swprintf(message, sizeof(message) / sizeof(message[0]),
                L"[profiler] %ls failed: %ls (GetLastError=%lu)\r\n", action, path.c_str(),
                static_cast<unsigned long>(error));
  ::OutputDebugStringW(message);
}

void append_row(const std::string& row) {
  const std::wstring path = profile_path();
  if (path.empty()) return;
  // 用 GENERIC_WRITE + 显式 seek 到末尾：FILE_APPEND_DATA 在 OPEN_ALWAYS 新建文件时
  // 某些 ACL / 卷组合会返回 ERROR_ACCESS_DENIED；诊断文件允许失败，但不能静默丢。
  HANDLE file = ::CreateFileW(path.c_str(), GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                              OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    report_file_error(L"open", path, ::GetLastError());
    return;
  }
  LARGE_INTEGER size{};
  LARGE_INTEGER end{};
  DWORD written = 0;
  if (!::GetFileSizeEx(file, &size)) {
    report_file_error(L"size", path, ::GetLastError());
  } else if (size.QuadPart == 0) {
    constexpr char kHeader[] =
        "elapsed_s,page,frame_count,frame_avg_us,frame_max_us,text_measure_count,"
        "text_measure_avg_us,page_switch_count,page_switch_avg_us,page_switch_max_us\r\n";
    if (!::WriteFile(file, kHeader, static_cast<DWORD>(sizeof(kHeader) - 1), &written, nullptr)) {
      report_file_error(L"write-header", path, ::GetLastError());
    }
  }
  ::SetFilePointerEx(file, end, nullptr, FILE_END);
  if (!::WriteFile(file, row.data(), static_cast<DWORD>(row.size()), &written, nullptr)) {
    report_file_error(L"write-row", path, ::GetLastError());
  }
  ::CloseHandle(file);
}

void ensure_started_locked(std::uint64_t now) {
  if (g_start_ticks != 0) return;
  g_start_ticks = now;
  g_last_flush_ticks = now;
}

// 调用方必须持有 g_stats_mutex。把这一秒的窗口数据格式化成一行并清零窗口计数；
// 落盘由调用方在锁外完成，避免磁盘慢时把下一帧统计也拖住。
void flush_locked(std::uint64_t now, std::string& out) {
  const std::uint64_t elapsed_s = (now - g_start_ticks) / qpc_frequency();
  const std::uint64_t text_count = g_text_count.exchange(0, std::memory_order_relaxed);
  const std::uint64_t text_sum_us = g_text_sum_us.exchange(0, std::memory_order_relaxed);

  const std::uint64_t frame_avg = g_frame_count == 0 ? 0 : g_frame_sum_us / g_frame_count;
  const std::uint64_t text_avg = text_count == 0 ? 0 : text_sum_us / text_count;
  const std::uint64_t page_avg =
      g_page_switch_count == 0 ? 0 : g_page_switch_sum_us / g_page_switch_count;
  char line[320];
  std::snprintf(line, sizeof(line),
                "%llu,%d,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu\r\n",
                static_cast<unsigned long long>(elapsed_s), g_last_painted_page,
                static_cast<unsigned long long>(g_frame_count),
                static_cast<unsigned long long>(frame_avg),
                static_cast<unsigned long long>(g_frame_max_us),
                static_cast<unsigned long long>(text_count),
                static_cast<unsigned long long>(text_avg),
                static_cast<unsigned long long>(g_page_switch_count),
                static_cast<unsigned long long>(page_avg),
                static_cast<unsigned long long>(g_page_switch_max_us));

  g_frame_count = g_frame_sum_us = g_frame_max_us = 0;
  g_page_switch_count = g_page_switch_sum_us = g_page_switch_max_us = 0;
  g_last_flush_ticks = now;
  out.assign(line);
}

}  // namespace

bool enabled() {
  int state = g_state.load(std::memory_order_acquire);
  if (state == 0) {
    const char* value = std::getenv("DORMOUSE_PROFILE");
    const bool on = value != nullptr && value[0] != '\0' && std::strcmp(value, "0") != 0;
    state = on ? 2 : 1;
    g_state.store(state, std::memory_order_release);
  }
  return state == 2;
}

void set_enabled(bool on) {
  g_state.store(on ? 2 : 1, std::memory_order_release);
}

void note_page_request() {
  if (!enabled()) return;
  std::lock_guard<std::mutex> lock(g_stats_mutex);
  g_page_request_ticks = qpc_ticks();
}

void tick() {
  if (!enabled()) return;
  const std::uint64_t now = qpc_ticks();
  std::string row;
  {
    std::lock_guard<std::mutex> lock(g_stats_mutex);
    ensure_started_locked(now);
    if (now - g_last_flush_ticks >= qpc_frequency()) {
      flush_locked(now, row);
    }
  }
  if (!row.empty()) append_row(row);
}

std::uint64_t frame_begin() {
  if (!enabled()) return 0;
  return qpc_ticks();
}

void frame_end(std::uint64_t begin_ticks, int page) {
  if (begin_ticks == 0 || !enabled()) return;
  const std::uint64_t now = qpc_ticks();
  const std::uint64_t frame_us = ticks_to_us(now - begin_ticks);

  std::string row;
  {
    std::lock_guard<std::mutex> lock(g_stats_mutex);
    ensure_started_locked(now);
    ++g_frame_count;
    g_frame_sum_us += frame_us;
    if (frame_us > g_frame_max_us) g_frame_max_us = frame_us;

    if (page != g_last_painted_page) {
      std::uint64_t switch_us = frame_us;
      if (g_page_request_ticks != 0 && now >= g_page_request_ticks) {
        switch_us = ticks_to_us(now - g_page_request_ticks);
      }
      g_page_request_ticks = 0;
      g_last_painted_page = page;
      ++g_page_switch_count;
      g_page_switch_sum_us += switch_us;
      if (switch_us > g_page_switch_max_us) g_page_switch_max_us = switch_us;
    }

    if (now - g_last_flush_ticks >= qpc_frequency()) {
      flush_locked(now, row);
    }
  }
  if (!row.empty()) append_row(row);
}

std::uint64_t text_begin() {
  if (!enabled()) return 0;
  return qpc_ticks();
}

void text_end(std::uint64_t begin_ticks) {
  if (begin_ticks == 0 || !enabled()) return;
  const std::uint64_t us = ticks_to_us(qpc_ticks() - begin_ticks);
  g_text_count.fetch_add(1, std::memory_order_relaxed);
  g_text_sum_us.fetch_add(us, std::memory_order_relaxed);
}

}  // namespace gui::profiler
