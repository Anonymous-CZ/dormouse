// 进程完整性级别：Win32 侧实现（纯逻辑在 process_integrity.h，见那里的完整说明）。
#include "gui/process_integrity.h"

#include <windows.h>

// 头里的 RID 字面量与 Win32 常量对拍：本头不 include windows.h，若哪天系统值变了，
// 这里编译期就会失败，而不是等到托盘失败文案说错原因。
static_assert(static_cast<std::uint32_t>(SECURITY_MANDATORY_UNTRUSTED_RID) == 0x0000u,
              "SECURITY_MANDATORY_UNTRUSTED_RID 变了");
static_assert(static_cast<std::uint32_t>(SECURITY_MANDATORY_LOW_RID) == 0x1000u,
              "SECURITY_MANDATORY_LOW_RID 变了");
static_assert(static_cast<std::uint32_t>(SECURITY_MANDATORY_MEDIUM_RID) == 0x2000u,
              "SECURITY_MANDATORY_MEDIUM_RID 变了");
static_assert(static_cast<std::uint32_t>(SECURITY_MANDATORY_MEDIUM_PLUS_RID) == 0x2100u,
              "SECURITY_MANDATORY_MEDIUM_PLUS_RID 变了");
static_assert(static_cast<std::uint32_t>(SECURITY_MANDATORY_HIGH_RID) == 0x3000u,
              "SECURITY_MANDATORY_HIGH_RID 变了");
static_assert(static_cast<std::uint32_t>(SECURITY_MANDATORY_SYSTEM_RID) == 0x4000u,
              "SECURITY_MANDATORY_SYSTEM_RID 变了");

namespace gui {
namespace process_integrity {

Level current_process_level() {
  HANDLE token = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return Level::Unknown;

  // TOKEN_MANDATORY_LABEL 末尾跟着一个可变长 SID，缓冲区给足即可（级别 SID 只有
  // 两个子授权，SECURITY_MAX_SID_SIZE 足够；仍按 API 返回的长度校验一次，
  // 避免结构被截断后读到垃圾 RID）。
  BYTE buf[sizeof(TOKEN_MANDATORY_LABEL) + SECURITY_MAX_SID_SIZE] = {};
  DWORD len = 0;
  const BOOL ok = GetTokenInformation(token, TokenIntegrityLevel, buf, sizeof(buf), &len);
  CloseHandle(token);
  if (!ok || len < sizeof(TOKEN_MANDATORY_LABEL)) return Level::Unknown;

  const auto* label = reinterpret_cast<const TOKEN_MANDATORY_LABEL*>(buf);
  if (label->Label.Sid == nullptr) return Level::Unknown;
  const UCHAR count = *GetSidSubAuthorityCount(label->Label.Sid);
  if (count == 0) return Level::Unknown;
  const DWORD* rid = GetSidSubAuthority(label->Label.Sid, static_cast<DWORD>(count - 1));
  if (rid == nullptr) return Level::Unknown;
  return level_from_rid(*rid);
}

std::string low_integrity_advice() {
  // ⚠ 这条会**整句**渲染进窗口底部的 toast（overlays.cpp 的 draw_toasts：单行、不折行，
  // 超宽时卡片左端会被推出窗口外 → 用户看到的是**句尾**）。因此：
  //   ① 长度控制在约 45 个汉字以内，保证与窗口那边的「托盘图标创建失败…」前缀拼起来
  //      也不超过 960 宽（100% DPI）的窗口；
  //   ② 最要紧的动作放**句尾** —— 万一窗口更窄被裁掉左半，留下的仍是可照做的那句；
  //   ③ 「为什么」的完整解释与 icacls 的具体写法进日志（low_integrity_log_detail）。
  return "程序在低完整性文件夹下运行，Windows 禁止其与任务栏通信；移到 C:\\ 或 "
         "%LOCALAPPDATA% 即可";
}

std::string low_integrity_log_detail() {
  // 日志里给出可照做的完整修法：用户拿到日志时不需要再猜「低完整性文件夹」是什么。
  return "原因：进程完整性级别低于 Medium，UIPI 拒绝其向任务栏发窗口消息，"
         "Shell_NotifyIcon 必然失败（ERROR_ACCESS_DENIED）。"
         "修法：把程序文件夹移到 C:\\ 或 %LOCALAPPDATA%；"
         "或对该文件夹执行 icacls \"<文件夹路径>\" /setintegritylevel Medium /T /C 去掉标签。";
}

}  // namespace process_integrity
}  // namespace gui
