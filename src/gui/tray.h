// Win32 托盘：独立线程 + HWND_MESSAGE 消息窗 + Shell_NotifyIconW。
// 左键切换主窗口显隐；右键在光标处弹出「快捷控制面板」（面板底部「更多 ⋯」回原生菜单）；
// 气泡通知；Tooltip 下一事件。
#pragma once

#include <functional>
#include <string>

#include <windows.h>

namespace gui {
namespace tray {

// 初始化托盘（独立线程内运行，阻塞至 Quit）。应在线程中调用。
// 所有回调都在托盘线程触发（quick_panel 除外，它由 UI 线程的面板窗口调用），
// 实现方负责转发到主线程。
struct Callbacks {
  std::function<void()> toggle_window;          // 左键：切换主窗口显隐
  std::function<void()> show_window;            // 菜单：打开主窗口
  std::function<void(int)> quick_hibernate;     // 菜单：N 分钟后休眠
  std::function<void(const std::string&)> power_action;  // 立即休眠/睡眠（直接进 10 秒倒计时）
  std::function<void()> goto_wake;              // 菜单：唤醒页
  std::function<void()> goto_settings;          // 菜单：设置页
  std::function<void()> check_update;           // 菜单：检查更新
  std::function<void()> quit;                   // 菜单：退出
  std::function<std::string()> tooltip_text;    // Tooltip 文案（下一事件）
  std::function<void()> quick_panel;            // 右键：弹出快捷控制面板
};

// 弹出托盘原生菜单（面板的「更多 ⋯」与右键的历史入口共用同一份菜单定义）。
//
// owner 会通过 WM_COMMAND 收到菜单命令 id，必须把它转交 dispatch_menu_command：
// 沿用既有取向，不在菜单的内部消息循环里直接执行动作（重入风险）。
void popup_menu(HWND owner, POINT pt);

// 派发一条菜单命令。返回 true 表示该 id 确实属于本模块的菜单。
bool dispatch_menu_command(int id);

// 启动托盘线程并等待图标注册结果（最长约 1.5s）。
// 返回 true = 图标已出现在托盘；false = 窗口创建或 NIM_ADD 失败，托盘不可用
// （调用方需回退到显示主窗口，否则 --tray 启动会得到一个看不见也点不到的进程）。
bool start(const Callbacks& cbs);
void stop();

// 图标当前是否真的在托盘里（与 start() 的返回值同义，供启动后的状态查询与提示文案用）。
// 与 enabled 的差别：托盘只有「注册成功 / 没注册」两态，没有中间态。
bool ready();

// 最近一次注册失败的原因（成功时为空串）。
//
// 存在的理由：托盘注册失败曾经**完全静默** —— window.cpp 只在 --tray 启动时才弹失败 toast，
// 无参数双击启动时 NIM_ADD 失败一声不吭，用户根本分不清「没注册上」和「注册上了但看不见」。
// 现在失败一律提示，并把这里的具体原因带上（GetLastError 的可读化文本）。
//
// 线程安全：内部加锁（托盘线程写、UI 线程读）。仅在失败路径调用一次，不在任何热路径上。
std::string last_error();

// 气泡通知的醒目程度。
// Info  = NIIF_NONE（当前默认，安静）；
// Alert = NIIF_WARNING（带警告图标，用于「N 秒后进入休眠」这类需要用户立刻反应的通知）。
// 两者在 Windows 10/11 上都由系统呈现为 Toast 并记入「操作中心」，点通知会唤出主窗口。
enum class NotifyLevel { Info, Alert };

// 气泡通知（线程安全，内部队列上限 4）。
void notify(const std::string& title, const std::string& text,
            NotifyLevel level = NotifyLevel::Info);

// 更新 Tooltip（下一次事件变化时调用）。
void update_tooltip(const std::string& text);

// DPI 变化时由主窗口推送：托盘消息窗（HWND_MESSAGE）收不到 WM_DPICHANGED，
// 必须由主窗口跨线程转发，托盘线程据此重建图标（按新 DPI 放大渲染，避免 4K 下糊）。
void notify_dpi_change(unsigned dpi);

}  // namespace tray
}  // namespace gui
