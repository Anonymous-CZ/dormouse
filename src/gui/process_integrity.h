// 进程完整性级别（Mandatory Integrity Level）查询。
//
// 存在的唯一理由：**低完整性进程无法注册托盘图标**。
//
//   Windows 自 Vista 起用完整性级别（IL）+ UIPI 隔离窗口消息：低 IL 进程不能向
//   高 IL 进程的窗口发消息。而 `Shell_NotifyIcon` 的实现是「找到任务栏窗口再发一条
//   私有消息」，目标任务栏（explorer.exe）跑在 Medium IL —— 于是**运行在 Low IL
//   的进程调 NIM_ADD 必然返回 FALSE，且 GetLastError() = ERROR_ACCESS_DENIED(5)**。
//
// 什么情况下本程序会掉到 Low IL：**exe 所在的文件夹带 Low 完整性标签**时，映像文件的
// 标签会被应用到新进程令牌上（实测：同一个 exe 放在带 Low 标签的目录下运行起来是
// Low IL，拷到普通目录下运行起来是 Medium IL；前者托盘 100% 失败，后者立刻成功）。
// 常见来源是安全软件 / 下载工具给某个目录树打了 Low 标签。从这种目录启动时，托盘、
// 全局热键、`SendInput` 到高 IL 窗口等一切依赖跨进程窗口通信的功能都会静默失效 ——
// 所以必须能查出真因，而不是把 ERROR_ACCESS_DENIED 当成「系统没给原因」。
//
// 分层：纯逻辑（RID → 级别、是否会被 UIPI 拦住、级别名）**内联在本头里**，可脱离
// windows.h 单测（见 test/test_process_integrity.cpp）；只有查令牌的 Win32 调用落在
// process_integrity.cpp。
#pragma once

#include <cstdint>
#include <string>

namespace gui {
namespace process_integrity {

// 与 Win32 的 SDDL 级别一一对应（RID 见 S-1-16-xxxx）。
enum class Level {
  Unknown = 0,
  Untrusted,   // S-1-16-0
  Low,         // S-1-16-4096
  Medium,      // S-1-16-8192
  MediumPlus,  // S-1-16-8448
  High,        // S-1-16-12288
  System,      // S-1-16-16384
};

// 令牌里 RID → 级别。**纯函数**，边界由单测钉死（不认识的 RID 一律 Unknown，
// 不猜「大概是 Medium」—— 判错会把「托盘注册失败」的排查带向错误方向）。
// 这里的字面量与 winnt.h 的 SECURITY_MANDATORY_*_RID 对拍（见 .cpp 的 static_assert）：
// 本头刻意不 include windows.h，才能让纯逻辑单测在无 Win32 依赖下链接。
inline Level level_from_rid(std::uint32_t rid) {
  switch (rid) {
    case 0x0000u: return Level::Untrusted;   // SECURITY_MANDATORY_UNTRUSTED_RID
    case 0x1000u: return Level::Low;         // SECURITY_MANDATORY_LOW_RID
    case 0x2000u: return Level::Medium;      // SECURITY_MANDATORY_MEDIUM_RID
    case 0x2100u: return Level::MediumPlus;  // SECURITY_MANDATORY_MEDIUM_PLUS_RID
    case 0x3000u: return Level::High;        // SECURITY_MANDATORY_HIGH_RID
    case 0x4000u: return Level::System;      // SECURITY_MANDATORY_SYSTEM_RID
    default: return Level::Unknown;          // 非法 / 中间值：如实说不认识
  }
}

// 该级别是否会被 UIPI 拦在任务栏（explorer，Medium IL）之外。
// 判据只有一条：**严格低于 Medium**。Medium 与更高都能正常通信；
// Unknown 不算「被拦」（查不出来时不要把用户引向错误的结论）。
inline bool blocks_shell_messaging(Level level) {
  switch (level) {
    case Level::Untrusted:
    case Level::Low:
      return true;
    case Level::Medium:
    case Level::MediumPlus:
    case Level::High:
    case Level::System:
    case Level::Unknown:
    default:
      return false;
  }
}

// 级别的短名（日志 / 提示文案用）。名字会进用户看到的文案，改动等于改诊断措辞。
inline const char* level_name(Level level) {
  switch (level) {
    case Level::Untrusted: return "untrusted";
    case Level::Low: return "low";
    case Level::Medium: return "medium";
    case Level::MediumPlus: return "medium-plus";
    case Level::High: return "high";
    case Level::System: return "system";
    case Level::Unknown:
    default: return "unknown";
  }
}

// 当前进程的完整性级别（OpenProcessToken + TokenIntegrityLevel）。
// 取不到令牌时返回 Unknown，绝不抛异常、绝不 abort —— 它只服务于诊断文案。
Level current_process_level();

// 「低完整性」这件事的解释：**短句进 toast、完整修法进日志**（toast 是单行不折行，
// 见 low_integrity_advice 的注释）。只在 blocks_shell_messaging(current_process_level())
// 为真时有意义。
std::string low_integrity_advice();
std::string low_integrity_log_detail();

}  // namespace process_integrity
}  // namespace gui
