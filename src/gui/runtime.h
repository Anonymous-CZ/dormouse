// GUI 运行期共享句柄。
// 原先 window.cpp 里的 g_hwnd / g_running / g_stop_event 是普通全局变量，
// 被云端线程、托盘线程与 UI 线程并发读写（数据竞争）。收敛到这里并改为原子量，
// 跨线程访问路径一目了然。
#pragma once

#include <windows.h>

#include <atomic>

namespace gui::runtime {

// 主窗口句柄。UI 线程创建/销毁，云端与托盘线程只读（用于 PostMessage）。
// 销毁后置空；PostMessage 到已销毁句柄只会返回 FALSE，无副作用。
inline std::atomic<HWND> main_hwnd{nullptr};

// 进程运行标志。UI 线程在 run() 进入/退出时写，云端线程每轮循环读。
inline std::atomic<bool> running{false};

// 云端线程退出信号。run() 创建与关闭，退出时 SetEvent 立即唤醒轮询线程。
inline HANDLE stop_event = nullptr;

// 「确认认领」唤醒信号。UI 线程 SetEvent 唤醒云端轮询线程立即重查状态，
// 否则用户要等满一个轮询周期（最低 10s）。
// 必须是自动重置事件（bManualReset=FALSE）：手动重置会让后续每轮等待立即返回，退化成忙循环。
// 同样由 run() 创建、退出路径 join 之后关闭。
inline HANDLE claim_event = nullptr;

// 请求重绘。可从任意线程调用（InvalidateRect 本身线程安全）。
inline void invalidate() {
  const HWND hwnd = main_hwnd.load(std::memory_order_relaxed);
  if (hwnd) InvalidateRect(hwnd, nullptr, FALSE);
}

}  // namespace gui::runtime
