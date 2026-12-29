// 截图功能的 GUI 侧装配（3.23.0）。
//
// 这是「配置 ↔ 覆盖层」之间唯一的收口点：
//   · 把 UiState.screenshot 快照成覆盖层要的 Options（覆盖层不读 config.toml）；
//   · 处理「全屏程序 / 指定程序在前台时让出热键」；
//   · 把覆盖层的结果回调成 Toast + 页面诊断行；
//   · 快照截图与贴图的非交互入口（热键、页面按钮、托盘面板共用）。
//
// 为什么不把这些直接写进 commands.cpp：热键分发、页面按钮、托盘面板三个入口都要用，
// 而 commands.cpp 已经 4000+ 行；把「怎么发起一次截图」收在这里，三处只调一个函数。
#pragma once

#include <string>

#include "gui/ui_state.h"

namespace gui::screenshot_host {

// 装配一次性回调（贴图编辑入口）。主窗口启动、UiState 就绪后调用一次。
void init(UiState& st);

// 交互式截图（框选 + 标注）。失败时把真因写进 st.screenshot.last_error 并弹 Toast。
bool start(UiState& st);

// 启动长截图会话（3.33.2）。触发点在覆盖层：编辑阶段里光标落在选区内滚动滚轮即请求，
// 结束回调登记后投递 kMsgScrollStart，由 window.cpp 调到这里。
// **必须晚于覆盖层窗口销毁**：会话第一帧是整屏抓屏，早一步就把覆盖层自己拍进去了。
void begin_scroll_session();

// 「立即截图」按钮 / 托盘面板 / 热键共用的入口（带让出判定 + 快照截图）。
void capture_now(UiState& st);

// 快速截图：光标所在显示器整屏，直接落盘 + 复制，不进入覆盖层。
void quick_capture(UiState& st);

// 热键入口：action 是 hotkey_math::Action 的数值。
void on_hotkey(UiState& st, int action);

// 贴图剪贴板内容（热键）。
void pin_clipboard(UiState& st);

// 显隐全部贴图（热键）。
void toggle_pins();

// 探测 DXGI 后端是否可用（建一次 D3D11 设备，几十毫秒）。
// **只允许在页面进场 / 用户点「重新探测」时调用**，不要在绘制帧里调。
void probe_dxgi(UiState& st);

// 复用主窗口每秒心跳，托盘隐藏时也能回收空闲设备。不会关闭贴图或改动剪贴板。
void release_idle_resources();

// 退出清理：关闭覆盖层与全部贴图窗口。必须在 GdiplusShutdown 之前调用。
void shutdown();

}  // namespace gui::screenshot_host
