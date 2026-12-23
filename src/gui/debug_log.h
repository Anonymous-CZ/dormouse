// 轻量诊断日志（3.23.3）。
//
// 为什么单独一个头：热键链路（hotkey_host）与截图链路（screenshot_host）都需要写同一份日志，
// 而两者互不依赖。与其在其中一个模块里另建一套，不如把「追加一行到 app data 下的某个文件」
// 这件事收成一处 —— 排查时只认一个文件、一种格式。
//
// 设计约束：
//   · 只追加、失败静默：日志不是功能，写不进去也不能影响热键或截图；
//   · 超过 256KB 直接重来：这些文件是给用户回贴的，不需要历史归档；
//   · 记的是「事件 + 结论」，绝不记画面内容。
//
// 3.40.10：从「读全文 → 追加 → 写临时文件 → 原子替换」改成 FILE_APPEND_DATA 追加写。
// 旧实现每写一行都要重写整份文件（日志长到 256KB 时一行就是 256KB 写入，还会带
// MOVEFILE_WRITE_THROUGH 同步刷盘）。热键诊断一行一次，实测一天放大到 ~300MB 磁盘写。
// 诊断日志不需要原子替换语义，追加写既能保留同一份内容，也把单次写入降到这一行的长度。
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>

#include "config_store.h"

namespace gui::debug_log {

// 单份日志的上限：超过后从空文件重新开始（与旧实现同口径：检查的是「写入前」的大小）。
inline constexpr uint64_t kMaxLogBytes = 256u * 1024u;

// 把一行追加到指定路径（带本地时间戳）。供 append() 与单测使用。
//
// FILE_APPEND_DATA 让每次 WriteFile 由系统原子地落到 EOF（只开 FILE_APPEND_DATA，不能再带
// GENERIC_WRITE —— 带 GENERIC_WRITE 时文件指针初始为 0，WriteFile 会从文件头覆盖而不是追加）。
// 超过上限时另开一个 GENERIC_WRITE 句柄截断：FILE_APPEND_DATA 句柄没有 SetEndOfFile 权限。
inline std::string make_record(const std::string& line) {
  SYSTEMTIME st{};
  ::GetLocalTime(&st);
  char ts[40] = {0};
  std::snprintf(ts, sizeof(ts), "%02d:%02d:%02d.%03d ", st.wHour, st.wMinute, st.wSecond,
                st.wMilliseconds);
  std::string record;
  record.reserve(32 + line.size() + 2);
  record += ts;
  record += line;
  record += "\r\n";
  return record;
}

// 异步队列也使用事件发生时已生成的时间戳，不能把落盘时间误当成按键时间。
inline void append_record_to_path(const std::wstring& path, const std::string& record) {
  if (path.empty()) return;
  // 进程内串行化「判超限 → 截断 → 追加」：并发线程不会在截断与新写入之间互相抹掉。
  static std::mutex append_mutex;
  std::lock_guard<std::mutex> lock(append_mutex);

  HANDLE file = ::CreateFileW(path.c_str(), FILE_APPEND_DATA,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                              OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) return;

  LARGE_INTEGER size{};
  if (::GetFileSizeEx(file, &size) && size.QuadPart > static_cast<LONGLONG>(kMaxLogBytes)) {
    HANDLE truncate = ::CreateFileW(path.c_str(), GENERIC_WRITE,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (truncate != INVALID_HANDLE_VALUE) {
      ::SetFilePointerEx(truncate, {}, nullptr, FILE_BEGIN);
      ::SetEndOfFile(truncate);
      ::CloseHandle(truncate);
    }
  }

  DWORD written = 0;
  ::WriteFile(file, record.data(), static_cast<DWORD>(record.size()), &written, nullptr);
  ::CloseHandle(file);
}

inline void append_line_to_path(const std::wstring& path, const std::string& line) {
  append_record_to_path(path, make_record(line));
}

inline void append(const wchar_t* file_name, const std::string& line) {
  if (file_name == nullptr) return;
  const std::wstring path = config_store::data_file_path(file_name);
  if (path.empty()) return;
  append_line_to_path(path, line);
}

}  // namespace gui::debug_log
