// 轻量诊断日志（3.23.3）。
//
// 为什么单独一个头：热键链路（hotkey_host）与截图链路（screenshot_host）都需要写同一份日志，
// 而两者互不依赖。与其在其中一个模块里另建一套，不如把「追加一行到 app data 下的某个文件」
// 这件事收成一处 —— 排查时只认一个文件、一种格式。
//
// 设计约束（与 config_store 的写盘一致）：
//   · 只追加、失败静默：日志不是功能，写不进去也不能影响热键或截图；
//   · 超过 256KB 直接重来：这些文件是给用户回贴的，不需要历史归档；
//   · 记的是「事件 + 结论」，绝不记画面内容。
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>

#include <cstdio>
#include <string>

#include "config_store.h"

namespace gui::debug_log {

inline void append(const wchar_t* file_name, const std::string& line) {
  if (file_name == nullptr) return;
  const std::wstring path = config_store::data_file_path(file_name);
  if (path.empty()) return;

  std::string text = config_store::read_text_file(path);
  if (text.size() > 256u * 1024u) text.clear();

  SYSTEMTIME st{};
  ::GetLocalTime(&st);
  char ts[40] = {0};
  std::snprintf(ts, sizeof(ts), "%02d:%02d:%02d.%03d ", st.wHour, st.wMinute, st.wSecond,
                st.wMilliseconds);
  text += ts;
  text += line;
  text += "\r\n";
  config_store::write_text_file_atomic(path, text);
}

}  // namespace gui::debug_log
