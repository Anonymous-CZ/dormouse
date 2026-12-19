// Windows 电源 API 手工 FFI —— 零第三方绑定依赖（对应 Rust 版 power.rs）。
// 仅用 6 个函数：休眠/睡眠、唤醒定时器（RTC）、本地时区偏移、当前 epoch。
#pragma once

#include <cstdint>
#include <string>

namespace power {

// 当前 epoch 毫秒（UTC）。
int64_t now_epoch_ms();

// 本地时区偏移毫秒数（本地时间 = UTC + offset）。
int64_t local_offset_ms();

// 系统是否允许休眠（是否启用休眠功能 / hibernate 文件存在）。
bool hibernate_allowed();

// 立即进入休眠（S4）。调用成功后本进程随系统冻结，唤醒后从下一行继续。
void hibernate();

// 立即进入睡眠（S3）。
void sleep();

// 布防 RTC 唤醒定时器：到点由固件唤醒机器。
// 返回原始 HANDLE（以 int64_t 存放以便跨线程传递）。句柄必须保持打开，
// 关闭句柄即撤销唤醒（进程进入休眠后内核对象依然存在）。
// 失败抛 std::runtime_error。
int64_t arm_wake_timer(int64_t due_epoch_ms);

// 撤销并释放唤醒定时器句柄。
void release_wake_timer(int64_t handle);

// 已布防的 RTC 唤醒定时器是否已触发。
// arm_wake_timer 建的是手动复位定时器（CREATE_WAITABLE_TIMER_MANUAL_RESET），触发后保持
// signaled 直到 release，因此这是「闹钟确实响过」的硬证据 —— 比只比 `now >= due` 更可靠
// （句柄一旦被回收就再也查不到，所以调用方必须在回收前判定）。
// 注意语义：定时器到点时机器若本来就醒着，同样会 signaled；本函数只回答「闹钟响没响」，
// 不负责回答「机器是否真的睡过」。
// 依赖：句柄必须带 SYNCHRONIZE 权限（arm_wake_timer 已保证），否则等待直接 WAIT_FAILED，
// 本函数会一直返回 false（「定时唤醒正常、保持清醒永不生效」就是这么来的）。
// 等待失败（WAIT_FAILED，例如句柄无权限或被关闭）也按「未触发」处理，不抛异常。
bool wake_timer_signaled(int64_t handle);

// 「唤醒后保持清醒」开关：置/清 ES_SYSTEM_REQUIRED（阻止系统因空闲自动进入睡眠/休眠）。
//
// 两条硬约束：
//   1) SetThreadExecutionState 是**线程级**请求，ES_CONTINUOUS 会一直生效到被清除，因此
//      必须在同一个线程成对调用。本工程固定只在调度线程（常驻到进程退出）调用，线程消亡
//      即请求自动失效，不需要额外的退出收尾。
//   2) 只拦「空闲自动」睡眠/休眠：显式的 SetSuspendState（自身计划、远程指令）、电源键、
//      合盖等用户动作照旧执行 —— 那是用户/程序的明确意图，不该被本功能吃掉。
// 返回是否调用成功（失败时调用方仍按窗口到期收尾，不会卡在「一直阻止睡眠」）。
bool set_keep_awake(bool on);

// 当前是否**挂着** ES_SYSTEM_REQUIRED 请求（由本程序置位）。
// 用于「显式休眠前确认请求真的撤掉了」：窗口状态清了不等于内核请求清了 —— 中间隔着
// 调度线程那一步，差几微秒也可能让 SetSuspendState 被系统拒绝。
bool keep_awake_requested();

// 立即锁定工作站（等价于 Win+L）。返回是否成功。
//
// 与 hibernate / sleep 同一类「用户明确意图」的动作，不受 set_keep_awake 的空闲抑制影响。
// 调试干跑（--debug-no-lock）：置位后本函数只返回 true、不真的锁屏 —— 验证闲置链路时
// 不必每次都被锁在外面输密码（与 power_remind 的 dry_run 同一范式）。
bool lock_workstation();
void set_lock_dry_run(bool on);
bool lock_dry_run();

// 当前供电方式：GetSystemPowerStatus 的 ACLineStatus（1=交流 0=电池 其它=未知）。
// 调用失败同样返回 255。之所以要这一项：电源方案的「允许使用唤醒定时器」(RTCWAKE) 是
// **交流/直流两套独立值**，判定必须按当前供电方式取对应那一套（见 wake_policy.h）。
unsigned char ac_line_status();

// 读取当前电源方案的「允许使用唤醒定时器」(RTCWAKE) 原始 stdout；失败返回空串
// （解析与判定一律交给 wake_policy.h，这里只负责取回原文）。
// 走 CreateProcess 起 powercfg.exe，实测百毫秒级 —— **只能在后台线程调用**，
// 与 display::diagnose_power 的 powercfg /requests 同一约定，禁止放进绘制帧。
std::string query_rtc_wake_setting();

}  // namespace power
