// 「临时禁用鼠标 / 键盘」的后台执行器（3.21.0，唯一跨线程出入口）。
//
// 这是本工程第二条全局输入钩子（第一条是 hotkey_host，3.16.0）。结构照抄它，但目标相反：
// 热键是「识别一个组合、放行其余」，本模块是「挡掉其余、只放行注入与紧急组合」。
// 改这里之前请先读完下面几条，每一条都对应一次真实的失控风险：
//
// 1) 为什么不用 BlockInput()：
//    · 它不能把鼠标 / 键盘分开禁（本需求的硬要求）；
//    · 它需要提权，而且会连**远程软件注入的输入**一起挡掉 —— 用来「配合远程控制」的功能
//      把远程控制本身挡死，等于自相矛盾。本模块放行 LLMHF_INJECTED / LLKHF_INJECTED，
//      因此远程端（SendInput / keybd_event / 虚拟驱动注入）照常能操作。
//
// 2) 钩子回调里**只做四件事**：把这次按键并进「修饰键 / U 是否按着」的记账、一次 combo
//    比较、一次 injected 位判断、一次 PostMessageW。回调运行在系统投递的低级钩子链上，
//    超时（LowLevelHooksTimeout，默认 3s）会被 Windows **静默摘钩** —— 表现是
//    「锁着锁着自己解开了」，事后无从查证。所以绝不读 UiState、绝不碰 GDI+、绝不做设备动作。
//
//    紧急组合的判定**不能**在回调里用 GetAsyncKeyState 现采（3.21.1 修的缺陷本体）：
//    本钩子会把每一个按键（含修饰键自身）吞掉，实测吞键后异步键状态与手指不同步，
//    「Ctrl+Alt+Shift 按住」时采样仍可能为 0，组合于是永不命中 —— 被锁住的人只能等倒计时
//    到期，而界面上完全看不出「按了没反应」。现在改为对**左右分开的物理码**（VK_LCONTROL…）
//    自行记账（`input_lock_math::apply_modifier_event`），装钩瞬间用异步状态取一次初值。
//    另外：组合判定排在 injected 放行**之前** —— 部分键盘驱动 / 远程桌面会把物理按键
//    标成 LLKHF_INJECTED，排在其后同样会「按了没反应」；解锁是恢复输入，注入端能解锁不是漏洞。
//
// 3) 生效值放在**进程级原子量**上（mask + 截止时刻），UI 线程写、钩子线程与云端线程读。
//    钩子回调里加锁会引入优先级反转（回调持锁 → 别的线程持锁等待 → 回调超时被摘钩），
//    因此热路径只读一个 uint32 位掩码。
//
// 4) **按需装钩**：两个开关都关时一个钩子都不装（不是「装了但回调立刻 return」）。
//    默认状态是关闭，因此升级后钩子句柄根本不存在，开销真的是 0。
//    鼠标钩子与键盘钩子分开差量装 / 卸：只禁键盘时不装鼠标钩子。
//
// 5) 计时用**单调钟**（GetTickCount64）判到期，epoch 毫秒只用于对外回显（网页端倒计时）。
//    用本地时间判到期的话，系统校时往回跳一小时就会让键鼠被锁一小时 —— 这是不可接受的失败方向。
//    仍然额外回显 epoch：网页端拿自己的时钟算倒计时，两端口径必须同源。
//
// 6) 紧急组合 `Ctrl+Alt+Shift+U` 走「钩子记账 → 投递 kMsgInputLockUnlock → UI 线程 release()」，
//    回调里绝不直接解除（保证「挡输入」与「解除」两件事永远不在同一条线程路径上抢状态）。
//
// 7) 自动解除全部收敛到 release()（幂等）：休眠 / 睡眠前（PBT_APMSUSPEND）、关机 / 重启
//    （WM_QUERYENDSESSION）、锁屏 / 注销 / 切换用户（WTS 会话通知）、倒计时到期、
//    紧急组合、云端指令、程序退出（钩子随进程消失）都走它。任何一条路径自己写一份
//    「清状态」的代码，就一定会有一条忘掉某个字段。
//
// 8) **主窗口销毁前必须调用 stop()**：钩子线程若在窗口已毁后仍返回 1，键鼠会卡死到进程退出。
//    它与 hotkey_host::stop() / display_host::stop() 排在同一条清理序列上。
//
// 能力边界（界面与文档都要如实写，不要当 bug 修）：清单是 asInvoker（非提权），
// 拦不住发往更高完整性级别窗口（UAC 确认框、任务管理器）的输入；Ctrl+Alt+Del 永远可用。
#pragma once

#include <cstdint>
#include <string>

#include <windows.h>

namespace gui::input_lock {

// 一次生效状态快照（值语义，调用方拷贝走）。线程安全：任意线程可读。
struct State {
  bool mouse = false;          // 鼠标是否正在被禁用
  bool keyboard = false;       // 键盘是否正在被禁用
  int64_t until_epoch_ms = 0;  // 解除时刻（epoch 毫秒，0 = 未禁用），给网页端回显与倒计时
  int64_t remain_ms = 0;       // 剩余毫秒（单调钟算出，已钳到 >= 0），给界面显示
};

// 启动钩子线程。hwnd 用于结果回投：
//   msg_unlock —— 紧急解锁组合被按下（不带载荷，UI 线程自己调 release()）；
//   msg_status —— 装卸结果已就绪（不带载荷，与 kMsgHotkeyStatus 同一约定：
//                 UI 线程收到后经 mouse_hook_installed() / last_error() 回读）。
// **不装钩子** —— 装不装由 apply() 决定，因此「先 start 后 apply」与「先 apply 后 start」
// 都成立（后者此时只是一次原子写入；真正装钩发生在 start() 内部线程起来的首次同步）。
// 幂等：重复调用只更新窗口句柄 / 消息号，不会起第二个线程。
void start(HWND hwnd, UINT msg_unlock, UINT msg_status);

// 请求 stop_token 并 join（先释放锁、再卸钩、最后退出线程）。幂等。**必须在主窗口销毁前调用。**
void stop();

// 钩子线程是否已启动。离屏截图（--screenshot）等不建窗口的路径不会启动它，
// 调用方据此显示「输入拦截不可用」而不是「已禁用」。
bool running();

// 立即生效（本机 3 秒反悔窗口由 commands 层负责，本函数不等待）：
//   mouse / keyboard 为要禁用的设备；minutes 经 input_lock_math::normalize_minutes 归一。
// 两个都 false 等价于 release()。
// **重复调用按「以新时长重新计时」处理**：锁定中改时长 / 远程延长 / 再勾一个设备
// 都以本次调用为起点重算截止时刻（界面上「剩余」因此会跳回满值，这是预期行为）。
void apply(bool mouse, bool keyboard, int minutes);

// 只改「挡哪些设备」，**不动**截止时刻。用于「锁定中关掉其中一个开关」这种缩小集合的操作：
// 走 apply 会把剩下那个设备的剩余时间重置成满值（等于用户一点鼠标就把键盘锁续了 15 分钟）。
// 两个都 false 等价于 release()。放大集合（新加一个设备）请走 apply —— 新设备需要自己的时长。
void set_devices(bool mouse, bool keyboard);

// 幂等解除：清掩码、卸钩子、清截止时刻。任何解除路径都只调它。
void release();

// 当前生效状态（任意线程可调）。已到期但 UI 线程还没走到 release() 的那一拍，
// 返回的 mouse/keyboard 仍是 true、remain_ms 为 0 —— 调用方用 remain_ms == 0 判「已经该解除」。
State state();

// 是否真的挂着钩子（设置页状态行据此区分「已禁用」与「装钩失败」）。
// 与 state().mouse / keyboard 刻意分开：请求了但 SetWindowsHookEx 失败时两者会不一致，
// 那时必须让用户看见，而不是静默失灵。
bool mouse_hook_installed();
bool keyboard_hook_installed();

// 装钩失败的原因（成功时为空）。供状态行与一次性 Toast。
std::string last_error();

}  // namespace gui::input_lock
