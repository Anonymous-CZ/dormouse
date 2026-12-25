// 软件启停的后台执行器（唯一跨线程出入口）。
//
// 为什么必须有这一层：`program_control::stop` 发出 WM_CLOSE 后要轮询等待进程退出，
// 最长等满 `graceful_close_timeout_sec`（默认 30s）；`launch` 在提权（elevate）时走
// `ShellExecuteEx("runas")`，会一直等用户点 UAC。这些一旦放在 UI 线程同步调用，
// 整个消息循环被堵死 —— 用户看到的就是「点了关闭后窗口长时间无响应，然后才弹
// 软件已关闭」（软件控制页的历史缺陷）。
//
// 线程模型（std::jthread + stop_token，与 process_probe::Worker / display_host 同款）：
//   UI 线程：request_start() / request_stop() 入队（只碰锁保护的队列）
//   工作线程：串行执行系统调用 → 结果写入结果队列 → PostMessage(kMsgProgramResult)
//   UI 线程：收到消息后 take() 逐条取走结果并落到 UiState，随后 invalidate()
// 工作线程绝不触碰 UiState / FrameContext / 任何 GDI+ 对象，也不调用 toast_queue()。
//
// 队列是 FIFO 而非 display_host 那样的覆盖式槽位：启停是「一次请求对应一条结果与
// 一条 Toast」的动作，覆盖会静默吞掉用户操作（例如连续关闭两个软件）。同一条软件
// 的重复点击由页面按钮的禁用态挡住。
#pragma once

#include <string>
#include <vector>

#include <windows.h>

#include "program_control.h"
#include "program_store.h"

namespace gui {
namespace program_runner {

enum class Kind { Start, Stop };

// 一次执行的结果（值语义）。kind == Start 时看 launch，kind == Stop 时看 stop。
struct Result {
  Kind kind = Kind::Start;
  std::string program_id;
  program_control::LaunchResult launch;
  program_control::StopResult stop;
};

// 启动工作线程。hwnd 用于结果回投（PostMessage），msg_result 通常传 kMsgProgramResult。
// 幂等：重复调用只更新窗口句柄/消息号，不会起第二个线程。
void start(HWND hwnd, UINT msg_result);

// 请求 stop_token 并 join。必须在窗口销毁后的清理路径调用（与 updater::stop_worker /
// display_host::stop 同处）。stop_callback 会同步置中断标志，正在轮询等待的关闭最多
// 再等一个轮询间隔（约 250ms）就放弃，避免退出时被 30s 的优雅关闭等待拖住；停止后
// 不再发布迟到结果或回投消息。
// 注意：提权启动中的 `ShellExecuteEx("runas")` 无法中断，此时 join 会等 UAC 结束。
void stop();

// 工作线程是否已启动。离屏截图（--screenshot）等不建窗口的路径不会启动它，
// 调用方据此决定「要不要把动作交给后台」，否则请求会石沉大海。
bool running();

// 入队一次启动 / 停止。返回 false 表示执行器未启动（请求未入队），
// 调用方应回退为直接调用 program_host 的同步接口。
// 两个请求都自带 profile 与 launches 的快照：工作线程只读自己的副本。
bool request_start(program_store::ProgramProfile profile);
bool request_stop(program_store::ProgramProfile profile,
                  std::vector<program_store::ManagedLaunch> launches);

// UI 线程取走一条结果。队列为空返回 false（不阻塞、不等待）。
bool take(Result& out);

}  // namespace gui::program_runner
}  // namespace gui
