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

// 交互式截图（框选 + 标注）。失败时把真因写进 st.screenshot.last_error 并弹 Toast。
bool start(UiState& st);

// 长截图触发监听超时定时器 ID（window.cpp 的 WM_TIMER 据此分派 watch_timeout）。
constexpr UINT_PTR kWatchTimerId = WM_APP + 1;
// 武装延迟定时器 ID：覆盖层结束回调时窗口还没销毁（前台仍是覆盖层自己），
// 推迟到销毁后再取目标窗口，否则 target 记错、比对永远不等。
constexpr UINT_PTR kArmTimerId = WM_APP + 2;

// 长截图触发（3.31.0）：截图完成后武装 3 秒滚动监听，命中即进入拼接会话。
// 由 window.cpp 的 WM_TIMER（kWatchTimerId 超时）调用解除武装。
void watch_timeout();
// 武装延迟到期（window.cpp 的 WM_TIMER 据此完成武装：此刻覆盖层已销毁、前台已归位）。
void arm_timeout();

// 监听钩子命中后真正启动会话（3.33.1）。由 window.cpp 处理 kMsgScrollStart 时调用：
// 钩子回调只负责投递，抓屏 + 建窗这些慢活动必须在消息循环里做（见 ui_ids.h 的注释）。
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

// 退出清理：关闭覆盖层与全部贴图窗口。必须在 GdiplusShutdown 之前调用。
void shutdown();

}  // namespace gui::screenshot_host
