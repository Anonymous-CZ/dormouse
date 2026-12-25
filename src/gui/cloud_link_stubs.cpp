// 纯离线构建（远控后端 = none）的云控空实现。
//
// DORMOUSE_REMOTE_BACKEND=none 时 cloud_link.cpp 不参与编译，但调用方
// （window.cpp 的云控线程、page_home 的远程卡片、commands.cpp 的配对命令）
// 与头文件保持同一套接口签名 —— 这里提供同名空实现，让调用方无需条件编译。
// 行为：配对与轮询全部为 no-op，远程卡片显示「未启用远控」。
#include "gui/cloud_link.h"

namespace gui::cloud_link {

void pair_from_clipboard(HWND) {}
void disable() {}
std::string status_text() { return "离线模式 · 当前构建未启用远控"; }
void cloud_worker(UiState&, std::stop_token) {}

// 能力组开关：离线构建没有远控，恒未授权、开关 no-op。
bool paired() { return false; }
bool capability_group_enabled(CapGroup) { return false; }
void set_capability_group(CapGroup, bool) {}

// 资源占用采样：离线构建没有云端线程，恒「无线程」。
ThreadUsage thread_usage() { return {}; }
bool remote_active() { return false; }

}  // namespace gui::cloud_link
