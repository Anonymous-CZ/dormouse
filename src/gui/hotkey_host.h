// 全局热键的后台执行器（唯一跨线程出入口，3.16.0）。
//
// 这是本工程**第一条**全局输入钩子（此前全仓库没有 SetWindowsHookEx / RegisterHotKey），
// 因此下面把「为什么这样做」写全一点，后来者改这里之前请先读完：
//
// 1) 钩子回调**只识别、只投递，绝不下发任何设备动作**。
//    回调运行在系统投递的低级钩子链上，超时（LowLevelHooksTimeout，默认 3s）会被 Windows
//    **静默摘钩** —— 用户侧表现是「热键时灵时不灵，再也不好了」，且没有任何日志可查。
//    而音量/亮度写入要走 WASAPI 与 DDC-CI（后者单次可阻塞数百毫秒），绝不能进这里。
//    所以回调里只有：一次整数比较、GetAsyncKeyState 采样、和最多 4 次按位比较、一次 PostMessage。
//
// 2) **按需装钩**：关闭时根本不SetWindowsHookEx。
//    这不是「装了但回调里立刻 return」—— 那仍然让每个鼠标移动 / 每次按键都过一遍本进程的
//    钩子链，也仍然可能被安全软件盯上。默认关闭（hotkey_math::kDefaultEnabled）意味着
//    升级后钩子句柄根本不存在，开销**真的是 0**。这是对「注意开启此功能的性能开销」
//    最彻底的答复。
//
// 3) 鼠标钩子与键盘钩子**分开按需装**：只有当某个动作真的绑了键盘触发器时才装
//    WH_KEYBOARD_LL。全都用滚轮（默认状态）时只装 WH_MOUSE_LL 一条。
//    键盘钩子比鼠标钩子贵得多（每次按键、每次 IME 候选都要过），不能无条件装。
//
// 4) **键盘组合键优先走 RegisterHotKey（3.23.3）**：低级键盘钩子收不到「前台是提权窗口」
//    （任务管理器、管理员终端）时键入的按键 —— 这是 UIPI 的既定行为，不是本工程的 bug。
//    RegisterHotKey 由系统输入线程处理，与完整性级别无关，因此每个键盘触发器都会先尝试
//    注册成系统热键（带 MOD_NOREPEAT，长按只触发一次）；只有注册失败（组合键被别的程序
//    占用）才退回钩子处理该动作。滚轮触发器仍然只能靠 WH_MOUSE_LL。
//
// 4) 生效值放在**进程级原子量**上（packed[kActionCount] + enabled + step_percent），
//    钩子线程只做 relaxed 读，UI 线程写。加锁会在钩子回调里引入优先级反转风险
//    （回调期间持有锁 → 别的线程持锁等待 → 回调超时被摘钩）。四条绑定各占一个
//    uint32_t，读到的是完整的一条（hotkey_math::pack 的位布局），不存在「读到半条」。
//
// 5) 投递只认runtime::main_hwnd 这一个原子句柄（与 tray / request_quit 同款）。
//    窗口销毁后 PostMessage 返回 FALSE 而不触碰任何对象 —— 钩子回调里绝不保存 HWND
//    的裸副本过夜，那正是「窗口关了之后进程偶发 0xC0000005」的经典成因。
//
// 6) stop() 先 UnhookWindowsHookEx 再 join，保证钩子线程不活过 COM / GDI+ 反初始化
//    （与 display_host::stop / sound_lock::stop 排在同一条清理序列上）。
#pragma once

#include <cstdint>
#include <string>

#include <windows.h>

#include "gui/hotkey_math.h"

namespace gui::hotkey_host {

// 启动钩子线程。hwnd 用于结果回投，msg_hotkey 传 kMsgHotkey（动作），
// msg_status 传 kMsgHotkeyStatus（装卸结果；只作「结果已就绪」的信号，不带载荷，
// 与 display_host 的结果消息同一约定 —— 状态由 UI 线程自己经 hotkey_host 的回读函数取）。
// **不装钩子** —— 装不装由 apply_config 的 enabled 决定，因此调用顺序上
// 「先 start 后 apply_config」和「先 apply_config 后 start」都成立（后者此时
// 只是一次原子写入；真正装钩发生在 start() 内部线程起来的首次同步）。
// 幂等：重复调用只更新窗口句柄 / 消息号，不会起第二个线程。
void start(HWND hwnd, UINT msg_hotkey, UINT msg_status);

// 请求 stop_token 并 join（先卸钩后 join）。幂等。必须在窗口销毁后的清理路径调用。
void stop();

// 钩子线程是否已启动。离屏截图（--screenshot）等不建窗口的路径不会启动它，
// 调用方据此决定要不要显示「已挂载」状态。
bool running();

// 应用配置：写生效值原子量，并按 enabled 与当前已装钩子做**差量**装 / 卸。
// 幂等（重复调用同一份配置不会重复 SetWindowsHookEx）。
//
// step_percent 会经 hotkey_math::normalize_step_percent 归一到 1/2/5/10 四档之一。
//
// ⚠ **本函数是异步的，返回时钩子多半还没装上。**
// 它只写原子量 + PostThreadMessage(kMsgHookSync)，真正的 SetWindowsHookExW 在钩子线程上执行。
// 因此调用方**绝不能**在调用后立刻读 hook_installed() 判断成败 —— 那一刻读到的必然是 false
// （UI 线程还没让出消息循环），会 100% 误判成「安装失败」。
// 成败只能由 kMsgHotkeyStatus → commands::handle_hotkey_status 判定。
void apply_config(bool enabled, int step_percent,
                  const hotkey_math::Binding (&bindings)[hotkey_math::kActionCount]);

// 生效值回读（设置页与 persist 都读它，而不是读 UiState 的镜像字段 —— 与
// sound_lock / wake_keepawake 同一约定：原子量是唯一真值来源）。
bool enabled();
int step_percent();
hotkey_math::Binding binding_at(hotkey_math::Action action);
void copy_bindings(hotkey_math::Binding (&out)[hotkey_math::kActionCount]);

// 采样「当前按住哪些修饰键」，返回 hotkey_math 的 kModXxx 按位或。
//
// 暴露出来是因为设置页的**录制捕获**要同一份采样：录制时不能用钩子转发来的事件
// （低级键盘钩子只给「是哪个键」，修饰键必须另采样）。两处各写一份 GetAsyncKeyState
// 迟早会漂 —— 漂了的表现是「钩子能触发、界面却显示不出来」。
uint8_t sample_mods();

// 当前是否真的挂着钩子（设置页展示「已挂载 / 未挂载」）。
// 与 enabled() 刻意分开：开关开着但 SetWindowsHookEx 失败（被别的进程占了低级钩子、
// 安全软件拦截）时，两者会不一致 —— 那时必须让用户看见，而不是静默失灵。
bool mouse_hook_installed();
bool keyboard_hook_installed();

// 装钩失败的原因（成功时为空）。供一次性 Toast；不是状态行常驻文案。
std::string last_error();

// WM_HOTKEY 的 wParam → 动作下标（不是我们注册的 id 时返回 -1）。
//
// 键盘组合键改走 RegisterHotKey 后（原因见 hotkey_host.h 顶部与 .cpp 里的注释：
// 低级键盘钩子收不到提权窗口的按键），窗口过程必须用这个函数解码 —— **不要自己减常数**，
// id 段只应该有一处定义。
int action_from_hotkey_id(unsigned long long id);

// 哪些组合键没能注册成系统级热键（被别的程序占用时的真因；空 = 全部成功）。
std::string register_error();

// 录制期间让键盘钩子「完全透明」。
//
// 为什么需要：设置页录制组合键时，键盘事件必须**原样到达主窗口**才能被 WM_KEYDOWN /
// WM_SYSKEYDOWN 捕获；而全局键盘钩子跑在这之前，一旦命中就会把事件吞掉（返回 1）。
// 于是「重录一条已绑定的组合键」永远录不到 —— 钩子先把第一下就吃了。
// 录制期间置true，两个键盘钩子回调立即透传（也顺带保证不会在用户点「录制」时
// 触发音量调节）。这期间滚轮钩子照常工作（录制流程本来就先选触发方向）。
void set_capture_active(bool active);
bool capture_active();

}  // namespace gui::hotkey_host
