// 置顶倒计时提醒浮层：第三个顶层小窗（与主窗口、托盘快捷面板并列）。
//
// 为什么需要它：Windows 侧的系统通知（托盘气泡 → Win10/11 Toast）在「窗口开着但没聚焦」时
// 实测不出现（起因无法从代码或文档确证，见 AGENTS.md），而休眠/睡眠是不可逆的破坏性动作 ——
// 不能把唯一的提醒押在一个会被系统策略抑制的通道上。本浮层完全在我们自己的进程里：
// 置顶、不抢焦点、不依赖专注助手/通知设置，只要用户在看这台机器就一定能看到。
//
// 线程契约（与 quick_panel 的约定同源）：
//   - 本模块所有 API 只在 UI 线程调用；
//   - **绝不抢焦点**：WS_EX_NOACTIVATE + SWP_NOACTIVATE，且不做任何 SetForegroundWindow。
//     用户在别的软件里打字时弹提醒，抢焦点等于把人家正在输入的半句话打断；
//   - 显示什么、要不要显示，由 window.cpp 每 200ms 依据「立即动作倒计时 / 计划提醒」两种来源
//     算好后经 update() 传进来（本模块不认识 UiState 的倒计时语义，只负责画与点）；
//   - 浮层有自己的命中表 / hover 状态，不复用主窗口的 g_hits 与 UiState::hover_id
//     （绘制前用 FrameContext::set_hover_id 覆盖给复用控件）。
#pragma once

#include <cstdint>
#include <string>

#include "gui/ui_state.h"

namespace scheduler {
class SchedulerApp;
}

namespace gui {
namespace power_alert {

// 本帧要展示的内容。
struct View {
  bool active = false;       // false = 收起浮层
  bool remind = false;       // true = 计划执行前提醒（两个按钮），false = 立即动作倒计时
  bool from_remote = false;  // 立即动作是否来自远程指令（决定是否画来源徽章）
  std::string action;        // "hibernate" | "sleep"
  std::string label;         // 计划名（提醒态，可空）
  int64_t due_at_ms = 0;     // 到期时刻
  int64_t total_ms = 10000;  // 总时长（算进度条比例；0 视为已走完）
};

// 显示 / 刷新 / 收起三合一：每拍调一次，view.active=false 即收起（幂等）。
// 窗口懒创建；创建失败时静默降级（窗口内提示 + 系统通知仍然有效），不影响倒计时与电源动作。
void update(UiState& st, scheduler::SchedulerApp& app, const View& view);

// 收起浮层（未显示时空操作）。
void hide();

bool visible();

// 请求重绘（剩余秒数变化 / 状态变化）。未显示时空操作。
void invalidate();

// 退出路径调用：销毁窗口并释放位图 / DC。必须在 GdiplusShutdown 与 reset_font_cache 之前
// （浮层的位图与自绘字体都是 GDI+ 对象，留到 GDI+ 关闭之后析构会访问冲突）。
void teardown();

}  // namespace power_alert
}  // namespace gui
