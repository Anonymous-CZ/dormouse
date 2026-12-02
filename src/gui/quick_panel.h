// 托盘右键快捷控制面板：一个独立的 WS_POPUP 顶层小窗（音量 / 静音 / 逐屏亮度 /
// 息屏·退出软件 / 「更多 ⋯」回原生菜单）。
//
// 为什么是独立窗口、而不是主窗口里的覆盖层：
//   - 托盘模式下主窗口常常是隐藏的，做成覆盖层就必须先把主窗口显示出来，违背「右键直接
//     看进度条」的意图；
//   - 托盘线程跑的是 HWND_MESSAGE 消息窗，且既有约定是「绝不碰 UiState / GDI+」，
//     因此可见窗口只能在 UI 线程创建。
//
// 线程契约（与 display_host 的约定同源）：
//   - 本模块所有 API 只在 UI 线程调用；
//   - 面板只读写 UiState::display，与显示页共用同一份真值源，因此两个窗口永远一致；
//   - 慢调用（音量 / 亮度 / 息屏广播）一律经 commands 的 commit_display_* 与 display_host
//     入队，工作线程绝不接触面板 HWND、位图或任何 GDI+ 对象；
//   - display_host 的结果只投递到主窗口，因此由主窗口在 handle_display_result 末尾调
//     invalidate() 通知面板重绘（同线程，直接 InvalidateRect）。
#pragma once

#include "gui/ui_state.h"

namespace gui {
namespace quick_panel {

// 在光标处弹出面板（首次调用时懒创建窗口）。已在显示时按「重新定位」处理，
// 并顺带入队一次真值刷新（音量即时、逐屏亮度走 DDC/WMI 较慢，结果异步回来）。
void show(UiState& st);

// 收起面板（未显示时为空操作）。拖拽中收起会同步释放捕获，避免下一次鼠标移动按旧轨迹改值。
void hide();

bool visible();

// 请求重绘（数据到达 / 倒计时推进 / 状态变化后调用）。面板未显示时空操作。
void invalidate();

// 退出路径调用：销毁窗口并释放位图 / DC。必须在 GdiplusShutdown 与 reset_font_cache 之前
// （面板位图与字体都是 GDI+ 对象，留到 GDI+ 关闭之后析构会访问冲突）。
void teardown();

}  // namespace quick_panel
}  // namespace gui
