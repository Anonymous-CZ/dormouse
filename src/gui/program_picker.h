// 软件选择器：弹出系统文件选择框挑 exe，并从所选 exe 派生表单字段。
//
// 为什么单独成模块：命令层（commands.cpp）不该同时承担「弹系统对话框」与
// 「解析 PE 版本资源」两类系统交互；抽出来后其它页面也能复用，纯派生规则再下沉到
// program_picker_rules.h 以便独立单测。
//
// 线程约定：两个入口都会弹模态窗口 / 读文件，只能在 UI 线程调用，
// 不要放进 program_host / display_host 之类的工作线程（那里没有消息泵，
// 模态对话框会卡死整个工作线程）。
#pragma once

#include <optional>
#include <string>

#include <windows.h>

namespace gui {
namespace program_picker {

// 弹出系统文件选择框（新版资源管理器样式；新版不可用时自动回退旧式对话框）。
// 返回所选 exe 的完整路径；用户取消或两条路径都拿不到时返回 nullopt。
// 契约：返回 nullopt 时调用方不得改动任何表单字段/状态。
std::optional<std::wstring> pick_executable(HWND owner);

// 从所选 exe 派生出的表单字段（文本均为 UTF-8，可直接写入 UiState / EDIT 控件）。
struct ExeFields {
  std::string name;               // 文件描述 → 产品名 → 文件名去扩展名（已裁剪到长度上限）
  std::string process_name;       // exe 文件名，如 "chrome.exe"
  std::string working_directory;  // exe 所在文件夹（无目录部分时为空串）
};

// 读取 exe 的版本资源并派生字段。任何一环失败都静默降级为文件名：
// 大量小工具根本没写版本资源，属正常情况，不该打扰用户。
ExeFields describe_executable(const std::wstring& exe_path);

}  // namespace program_picker
}  // namespace gui
