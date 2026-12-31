// GUI 层共享标识：页面、命令、布局常量、自定义消息、动态命令编解码。
// 只放数据与纯函数，不依赖任何绘制/状态模块，供 window.cpp 与各页面模块共享，
// 避免「页面绘制」与「命令分派」两边各维护一份枚举。
#pragma once

#include <cstdint>
#include <cstdio>
#include <string>

#include <windows.h>

#include "gui/time_picker_math.h"  // kTimePickerCmd 段的编号语义（纯逻辑，无 windows 依赖）
#include "power.h"

namespace gui {

// ───────────────────────── 时间与格式化小工具 ─────────────────────────
// 页面绘制、对话框倒计时、命令处理都会用到，放在最底层的 GUI 头里共享。

// 当前 epoch 毫秒
inline int64_t now_ms() { return power::now_epoch_ms(); }

// 秒数 → "HH:MM:SS"
inline std::string fmt_countdown(int64_t seconds) {
  if (seconds < 0) seconds = 0;
  const int h = static_cast<int>(seconds / 3600);
  const int m = static_cast<int>((seconds % 3600) / 60);
  const int s = static_cast<int>(seconds % 60);
  char buf[16];
  std::snprintf(buf, sizeof(buf), "%02d:%02d:%02d", h, m, s);
  return buf;
}

// ───────────────────────── 窗口与布局 ─────────────────────────

constexpr int kWindowW = 960;
constexpr int kWindowH = 680;
constexpr int kMinW = 760;
// 最小高度 700（620 → 700，跟 3.9.6 的唤醒页改版）：唤醒页是**固定布局、不参与滚动**的页面。
// 3.9.6 起顶部布防状态压成 56 高单行条、「自定义」拆成「倒计时唤醒」72 与「定点唤醒」108
// 两张卡片（后者多一行重复日程选择与一行说明），内容底部 ≈ 654 逻辑单位（含顶部 20 内边距），
// 再加底部 20 内边距仍需约 24 单位余量，故取 700。窗口能缩到的最小高度必须仍容得下它，
// 否则最小尺寸下「能力边界」卡片与底部的复制按钮会被推到可视区外且无法滚动看到。
// 其余页面要么更矮（主页），要么自带滚动（计划中心/设置/软件/显示），抬高上限不产生影响。
// 注意：3.14.0 唤醒页用掉约 14 单位余量（内容底部 ≈668），剩下的只够再塞很矮的一行；
// 再往上加内容必须同步抬高 kMinH。
// 另：默认窗口高 kWindowH = 680 仍容得下新的内容底部（654 + 20 内边距 = 674），不需要动。
constexpr int kMinH = 700;
// 3.37.0：240 → 180，侧边栏原先比内容区的一半还宽，视觉上主次失衡（用户反馈）。
constexpr int kNavW = 152;

// 主窗口自绘顶栏。使用客户区绘制后，标题、图标和系统按钮可以与应用主题保持一致，
// 同时仍通过 WM_NCHITTEST 返回标准 HTMINBUTTON / HTMAXBUTTON / HTCLOSE 命中码。
constexpr float kTitlebarH = 50.0f;
constexpr float kTitlebarButtonW = 46.0f;
constexpr float kWindowResizeBorder = 8.0f;

// 内容区相对侧栏 / 窗口边缘的内边距（current_layout 用）
constexpr float kContentPadX = 16.0f;
constexpr float kContentPadTop = 20.0f;
constexpr float kContentPadBottom = 20.0f;

// UI 心跳定时器 ID。周期不再在此定死：初始周期与后续动态调档全部以 gui/paint_cadence.h
// 的 kActiveIntervalMs / kIdleIntervalMs 为唯一真源（200ms 前台活跃档 / 1000ms 后台空闲档，
// 按窗口关注度与页面内容分档，详见 paint_cadence.h 的契约注释与 test_paint_cadence）。
constexpr UINT_PTR kTimerUI = 1;

// 声音锁表头（三频段实时幅度条）的**独立**重绘定时器（3.12.3）。
// 为什么单独一个：表头需要比逻辑心跳更密的节拍（100ms），但逻辑心跳每拍还要跑远程指令消费、
// 调度事件、到期判定、落盘防抖等与表头无关的活 —— 把心跳一起提到 10~20Hz 会白花四倍 CPU。
// 这个定时器的处理函数只做「取一次电平快照 + 内容变了才重绘」，不跑任何逻辑。
// 周期与开关同样是差量更新：真源在 paint_cadence::decide() 的 meter_interval_ms（0 = 关掉）。
constexpr UINT_PTR kTimerMeter = 2;

// 悬浮提示延时：鼠标停住这么久才弹出。
// 依赖 kTimerUI 的 200ms 节拍检查到点（见 window.cpp 的 WM_TIMER）：软件控制页属静态页、
// 不参与周期性重绘，到点必须自己补一次 invalidate，否则提示永远不会出现。
// 450ms 取「比 200ms 节拍慢半拍、又明显快于人眼等待」的位置，横扫一排按钮时不会闪气泡。
constexpr int64_t kTooltipDelayMs = 450;

// ───────────────────────── 自定义消息 ─────────────────────────

// 云端指令到达通知：走 Win32 消息队列驱动 UI 处理（替代定时器轮询队列）
constexpr UINT kMsgRemoteCmd = WM_APP + 1;

// 升级推送：版本检查结果到达（updater 工作线程投递，结果经 updater::take_check_result 取走）
constexpr UINT kMsgUpdateReady = WM_APP + 2;

// 升级推送：下载/安装结果到达（updater 工作线程投递，结果经 updater::take_install_result 取走）
constexpr UINT kMsgUpdateDone = WM_APP + 3;

// 认领状态重查完成：云端线程投递，结果由 UI 线程经 cloud_link::handle_claim_result 取走。
// 只作「结果已就绪」的信号，不带载荷（wParam/lParam 留空）。
constexpr UINT kMsgClaimChecked = WM_APP + 4;

// 托盘动作通知：托盘菜单运行在独立线程，回调必须 PostMessage 回 UI 线程执行，
// 不得直接改写 UI 状态（否则与 WM_PAINT 并发读写同一批字段，构成数据竞争）。
constexpr UINT kMsgTrayAction = WM_APP + 5;

// 显示与音量页：真值读取/写入结果到达（display_host 工作线程投递，结果经
// display_host::take 取走）。只作「结果已就绪」的信号，不带载荷（wParam/lParam 留空）。
// 亮度走 DDC/CI，单屏读取可能阻塞数百毫秒，因此绝不能在绘制帧里同步调用。
constexpr UINT kMsgDisplayResult = WM_APP + 6;

// 软件控制页：启动/关闭结果到达（program_runner 工作线程投递，结果经
// program_runner::take 取走）。只作「结果已就绪」的信号，不带载荷（wParam/lParam 留空）。
// 优雅关闭最长等 graceful_close_timeout_sec（默认 30s），提权启动还要等 UAC，
// 因此绝不能在 UI 线程同步执行（历史上的「关闭软件后窗口无响应」即此）。
constexpr UINT kMsgProgramResult = WM_APP + 7;

// 全局热键命中（3.16.0）：钩子线程（hotkey_host）投递，wParam = hotkey_math::Action，
// lParam 留空。**钩子线程只带动作编号，绝不触碰 UiState / GDI+** —— 它只做「识别 + 投递」，
// 真正的音量 / 亮度计算与下发都在 UI 线程（commands::apply_hotkey）。
// 载荷为什么只带枚举而不带其它：钩子回调必须在毫秒级返回，多读一个字段都是风险。
constexpr UINT kMsgHotkey = WM_APP + 8;

// 全局热键的装 / 卸结果（3.16.0）：钩子线程投递。只作「状态已就绪」的信号，不带载荷
// （与 kMsgDisplayResult 同一约定）—— UI 线程收到后自己经 hotkey_host 的回读函数取
// hook_installed() / last_error()。单独一条消息而不是复用 kMsgHotkey，是因为两者的
// 语义完全不同：前者要执行动作，后者只更新界面状态并（失败时）弹一次 Toast。
constexpr UINT kMsgHotkeyStatus = WM_APP + 9;

// 外部请求退出（3.16.0）：**唯一的进程外退出通道**，由 tools\stop-running-instance.ps1
// 用 FindWindowW(L"dormouse_main") + PostMessageW 投递，打包脚本靠它在复制 exe 之前
// 让运行中的实例走一次**真优雅退出**。
//
// 为什么需要它（不是「有托盘菜单的退出」就够）：
//   · 打包要覆盖 public\downloads\dormouse.exe，而正在运行的实例会锁住该文件；
//     托盘图标又可能不显示（这正是 3.16.0 修掉的 explorer 重启丢图标问题），
//     于是用户既关不掉、也找不到入口，打包直接失败。
//   · 强杀（taskkill /F）会丢未落盘的设置（防抖窗口内）并打断自更新。
//
// 为什么不复用 WM_CLOSE：它的行为取决于「最小化到托盘」开关，开启时只 ShowWindow(SW_HIDE)
// **根本不退出**（process 仍在、文件照锁）。
//
// 处理逻辑刻意只有一行 request_quit() —— 与托盘菜单「退出」、快捷面板「退出软件」
// 共用同一份实现（request_quit → kMsgTrayAction(Quit)），因此退出前的
// flush_persist + plan_host::flush 落盘序列一个不少，不会出现「两条退出路径只保全了一条」。
constexpr UINT kMsgRequestQuit = WM_APP + 10;

// 紧急解锁组合被按下（3.21.0）：input_lock 的键盘钩子投递。不带载荷
// （与 kMsgHotkeyStatus 同一约定）—— UI 线程收到后自己调 input_lock::release()，
// 于是「来源」只影响文案、不影响解除动作本身。
// **这条消息的意义是「被锁住的人还能自救」**：一旦哪天它被漏处理，用户只能等倒计时到期
// 或按 Ctrl+Alt+Del 注销，且界面上完全看不出「组合按了没反应」。
constexpr UINT kMsgInputLockUnlock = WM_APP + 11;

// 键鼠禁用的装 / 卸钩结果（3.21.0）：input_lock 的钩子线程投递。只作「状态已就绪」的信号，
// 不带载荷 —— UI 线程收到后经 input_lock::mouse_hook_installed() / last_error() 回读，
// 装钩失败时把开关弹回关闭并弹一次 Toast（与 kMsgHotkeyStatus 完全同款）。
constexpr UINT kMsgInputLockStatus = WM_APP + 12;

// 长截图会话该开始了（3.33.2）：覆盖层在选区内收到滚轮后，结束回调只投递这一条消息。
// 为什么必须绕一圈消息：会话启动要整屏抓一次屏（几十~上百毫秒）+ 建三个窗口，而覆盖层
// 结束回调发生时它的窗口**还没销毁** —— 直接抓会把暗幕和工具栏拼进第一帧。投递消息后，
// 处理它时窗口早已销毁、前台已归位，首帧才是用户真正想拼的那一屏。
constexpr UINT kMsgScrollStart = WM_APP + 14;

// 软件联动流水线：后台执行器投递，结果经 pipeline_host::take 取走。
constexpr UINT kMsgPipelineResult = WM_APP + 15;

// ───────────────────────── 页面 ─────────────────────────

enum class Page {
  Home = 0,
  Plans = 1,
  Wake = 2,
  Programs = 3,
  Settings = 4,
  Display = 5,
  Volume = 6,
  Metrics = 7,
  Screenshot = 8,
  // 数据页（3.43.0，原「键盘」页）：核心指标概览 + 近期活动 + 今日按键热力分布。
  // 枚举名沿用 Keyboard（改动面太大，且命令 / 命中段都叫这个），UI 上一律显示「数据」。
  Keyboard = 9
};

constexpr int kPageCount = 10;

// ───────────────────────── 命令 ─────────────────────────

// 命中表里的命令 ID。数值本身无外部含义（不落盘、不出进程），
// 但保留原有取值以降低改动风险；已删除的死项不再占位。
enum Cmd {
  CMD_NONE = 0,

  // 导航
  CMD_NAV_HOME = 2,
  CMD_NAV_PLANS = 3,
  CMD_NAV_WAKE = 4,
  CMD_NAV_SETTINGS = 5,
  CMD_NAV_PROGRAMS = 6,
  CMD_NAV_DISPLAY = 7,
  CMD_NAV_METRICS = 8,
  // 「截图」页（3.23.0）。9 是导航段里唯一空位（10 起是主页命令）。
  CMD_NAV_SCREENSHOT = 9,
  // 独立音量页沿用显示与音量页原有后台数据，只增加一个导航入口。
  CMD_NAV_VOLUME = 21,
  // 「数据」页（3.43.0）：核心指标概览 + 近期活动 + 今日按键热力分布。
  // 25 是导航段里剩下的空位（22=主页未认领提示，23/24=主页撤销命令，10 起是主页命令）
  // —— 与它们互不重叠。
  CMD_NAV_KEYBOARD = 25,

  // 主页
  CMD_HOME_HIB30 = 10,
  CMD_HOME_HIB60 = 11,
  CMD_HOME_HIB120 = 12,
  CMD_HOME_SET_WAKE = 13,
  CMD_HOME_NOW_HIB = 14,
  CMD_HOME_NOW_SLEEP = 15,
  CMD_HOME_WAKE_8H = 16,
  CMD_HOME_WAKE_TMR8 = 17,
  CMD_HOME_WAKE_DISARM = 18,
  // 空态 hero 上的「30 分钟后休眠」。与快捷卡的 CMD_HOME_HIB30 动作相同但必须是
  // 独立 ID：两者会同时出现在同一帧，共用一个 ID 会导致 hover 时两个按钮一起高亮。
  CMD_HOME_HERO_HIB30 = 19,
  CMD_DISMISS_HIB_WARN = 20,
  CMD_DISMISS_UNCLAIMED = 22,
  // 3.38.x 主页状态条：撤销待执行的休眠计划 / 撤销当前「唤醒后保持不休眠」窗口。
  // 两者必须是独立号位，不能借别的命令（否则 hover 与点击会串到另一行）。
  CMD_HOME_HIB_DISARM = 23,
  CMD_HOME_KEEP_DISARM = 24,

  // 计划中心页（3.14.0 起取代原「计划页」：统一管理电源计划与软件计划）
  CMD_PLANS_NEW = 30,
  CMD_PLANS_CREATE = 31,
  CMD_PLANS_CANCEL_FORM = 32,
  CMD_PLANS_FILTER_ALL = 33,
  CMD_PLANS_FILTER_ACTIVE = 34,
  CMD_PLANS_FILTER_DONE = 35,
  // 打开「目标软件」选择弹层（仅软件类计划可见）。选择结果由弹层里的行命令回填，
  // 见 kPlanProgramCmdBase。
  CMD_PLANS_PICK_PROGRAM = 36,
  // 打开「选择时刻」弹层（3.15.0，取代原生的 DTP 时间选择器）。弹层内的格子命令见
  // kTimePickerCmdBase；结果由 commands 的 apply_time_picker 写回 plan_time 输入框。
  CMD_PLANS_PICK_TIME = 37,

  // 唤醒页
  CMD_WAKE_8H = 40,
  CMD_WAKE_TMR8 = 41,
  CMD_WAKE_DISARM = 42,
  CMD_WAKE_SET_HOURS = 43,
  CMD_WAKE_SET_AT = 44,
  // 「能力边界」卡片底部的复制按钮。复制内容随电源策略结论变化（修复 / 验证 / 查询命令，
  // 见 wake_policy::copy_command）：RTCWAKE 不是「启用」时给修复命令，正常时给验证命令。
  CMD_WAKE_COPY_CMD = 45,
  // 「唤醒后保持清醒」时长（分钟，0 = 关闭）的「应用」按钮。
  CMD_WAKE_SET_KEEP = 46,
  // 定点唤醒的「重复方式」分段选择（一次性 / 每天 / 工作日）。点一下只改 UiState 的选择
  // 意图（wake_repeat_sel），真正置入重复生效态发生在「布防」按钮（CMD_WAKE_SET_AT）里
  // —— 与设置页主题分段同款：选择器只负责选，动作按钮才落地。
  CMD_WAKE_REPEAT_ONCE = 47,
  CMD_WAKE_REPEAT_DAILY = 48,
  CMD_WAKE_REPEAT_WEEKDAY = 49,
  // 3.14.0：重复方式补齐「每周指定星期」，与计划中心共用同一套 wake_repeat::Spec。
  CMD_WAKE_REPEAT_WEEKLY = 100,
  // 打开「选择时刻」弹层（唤醒页的定点唤醒，3.15.0）。
  CMD_WAKE_PICK_TIME = 108,

  // 设置页
  CMD_SET_AUTOSTART = 50,
  CMD_SET_TRAY_MIN = 51,
  CMD_SET_REMIND = 52,
  CMD_SET_THEME_LIGHT = 53,
  CMD_SET_THEME_DARK = 54,
  CMD_SET_THEME_SYS = 55,
  CMD_SET_REMIND_LEAD = 56,
  CMD_SET_PAIR_DEVICE = 57,
  CMD_SET_DISABLE_REMOTE = 58,
  CMD_SET_HISTORY_TOGGLE = 59,
  CMD_SET_POLL_INTERVAL = 60,
  // 远控能力组开关（3.27 起；危险组点击先弹确认）。
  // 63–67 落在 CMD_SET_CHECK_UPDATE(62) 与对话框(70) 之间的空档，必须逐条登记进
  // is_settings_command。闭区间上界停在 62 时，悬停能命中、点击却被计划中心兜底吃掉。
  CMD_SET_REMOTE_CAP_0 = 63,
  CMD_SET_REMOTE_CAP_1 = 64,
  CMD_SET_REMOTE_CAP_2 = 65,
  CMD_SET_REMOTE_CAP_3 = 66,
  CMD_SET_REMOTE_CAP_4 = 67,
  // 「上报间隔」应用（3.32.0）：同样落在 62 与对话框(70) 之间的空档，必须登记进
  // is_settings_command，否则点击被计划中心兜底吃掉（悬停能命中、点击没反应）。
  CMD_SET_PUSH_INTERVAL = 68,
  // 「性能监控页」开关（3.40.15）：开关在设置页常规区，关掉后侧栏不显示性能监控页也不采样。
  CMD_SET_METRICS_PAGE = 69,
  // 「数据页」开关（3.43.0，原「键盘页」）：默认开，关掉后侧栏不显示数据页、
  // 并同时卸载键盘与鼠标两个低级钩子（不再统计）。
  // 76 是设置段外的第一个空位（70..75 是模态对话框 / 升级对话框），并已登记进 is_settings_command。
  CMD_SET_KEYBOARD_PAGE = 76,
  CMD_SET_OPEN_PROGRAM_CONFIG = 61,
  CMD_SET_CHECK_UPDATE = 62,

  // 软件控制页
  CMD_PROGRAM_NEW = 80,
  CMD_PROGRAM_SAVE = 81,
  CMD_PROGRAM_CANCEL = 82,
  CMD_PROGRAM_BROWSE = 83,
  CMD_PROGRAM_TOGGLE_ENABLED = 84,
  CMD_PROGRAM_START = 85,
  CMD_PROGRAM_STOP = 86,
  CMD_PROGRAM_DELETE = 87,
  CMD_PROGRAM_TOGGLE_ELEVATE = 88,
  CMD_PROGRAM_TOGGLE_FORCE = 89,
  CMD_PROGRAM_TOGGLE_HIBERNATE = 90,
  CMD_PROGRAM_TOGGLE_SLEEP = 91,
  CMD_PROGRAM_SELECT = 92,
  // 软件联动工作区单独编号，避开唤醒页每周选择器的 100..108。
  CMD_PROGRAMS_CONFIG = 31000,
  CMD_PROGRAMS_PIPELINES,
  CMD_PIPELINE_NEW,
  CMD_PIPELINE_SAVE,
  CMD_PIPELINE_CANCEL,
  CMD_PIPELINE_TRIGGER_PROGRAM,
  CMD_PIPELINE_FIRE_RUNNING,
  CMD_PIPELINE_NODE_NEW,
  CMD_PIPELINE_NODE_SAVE,
  CMD_PIPELINE_NODE_CANCEL,
  CMD_PIPELINE_NODE_PROGRAM,
  CMD_PIPELINE_NODE_ENABLED,
  CMD_PIPELINE_TRIGGER_FIRST = 31020,
  CMD_PIPELINE_TRIGGER_LAST = 31022,
  CMD_PIPELINE_NODE_KIND_FIRST = 31030,
  CMD_PIPELINE_NODE_KIND_LAST = 31040,


  // 显示与音量页（独立区段 160+，与导航/其它页命令互不重叠）。
  // 慢调用（亮度 DDC/WMI、powercfg 诊断、息屏广播）一律经 display_host 工作线程执行。
  CMD_DISPLAY_REFRESH = 160,       // 重读真值（音量 + 逐屏亮度 + 软件音量会话）
  CMD_DISPLAY_MUTE_TOGGLE = 161,   // 静音 / 取消静音
  CMD_DISPLAY_MONITOR_OFF = 162,   // 息屏
  CMD_DISPLAY_MONITOR_ON = 163,    // 点亮显示器
  CMD_DISPLAY_DIAGNOSE = 164,      // 待机阻止诊断（powercfg /requests + 空闲时长）
  CMD_DISPLAY_VOL_STEP_DOWN = 165, // 音量 -5（给键盘/无拖拽场景兜底）
  CMD_DISPLAY_VOL_STEP_UP = 166,   // 音量 +5
  // 主音量滑块：同时是「命中目标」与「拖拽目标」。拖动期间 window.cpp 只改本地值，
  // 松手才入队一次 Apply（DDC / WASAPI 写入都有速率限制，绝不能每帧一次）。
  // 逐屏亮度与逐软件音量的滑块各自占一个「行段」（见下面的 20000 / 21000 段）：
  // 每块屏、每个程序都要独立拖动，不能再共用一条滑块命令。
  CMD_DISPLAY_VOL_SLIDER = 169,
  // 音量卡片的「展开 / 收起」按钮（展开后是逐软件音量列表）。
  // 167/168/170 是原「单条亮度滑块 + 两个亮度步进按钮」让出来的号位，这里刻意留着不复用：
  // 号位本身无外部含义，但相邻号位连续能让「哪个号对应哪条命令」在回看 diff 时一眼对上。
  CMD_DISPLAY_VOLUME_EXPAND = 171,
  // 声音锁：开关（普通点击）+ 门限红线（拖动目标，必须同步进 is_slider_command，
  // 否则按下去不会进入拖拽态，表现为「红线拖不动」）。
  CMD_DISPLAY_SOUND_LOCK_TOGGLE = 172,
  CMD_DISPLAY_SOUND_LOCK_LIMIT = 173,
  // 响应速度（3.15.2）：四格档位（普通点击，一格一个命令，序号与
  // sound_lock_math::preset_at 的下标同序）+ 两条自定义滑块（拖动目标，同样必须进
  // is_slider_command）。档位格的号位刻意连续：`命令 − 基址 = 档位下标`。
  CMD_DISPLAY_SOUND_LOCK_SPEED_FIRST = 174,  // = 灵敏（Sensitive）
  CMD_DISPLAY_SOUND_LOCK_SPEED_LAST = 177,   // = 自定义（Custom）
  CMD_DISPLAY_SOUND_LOCK_ATTACK = 178,       // 「压低响应」滑块
  CMD_DISPLAY_SOUND_LOCK_RECOVERY = 179,     // 「恢复速度」滑块
  // 峰值灵敏度（3.15.3）：四格档位（普通点击，一格一个命令，序号与
  // sound_lock_math::peak_sense_at 的下标同序）。与响应速度档位格同一约定：
  // `命令 − 基址 = 档位下标`。它**不是**滑块（不进 is_slider_command）——
  // 选中即刻生效，走普通点击路径（WM_LBUTTONUP → dispatch_command → 落盘）。
  CMD_DISPLAY_SOUND_LOCK_PEAK_FIRST = 180,  // = 关闭（Off，默认档）
  CMD_DISPLAY_SOUND_LOCK_PEAK_LAST = 183,   // = 激进（Aggressive）
  // 屏幕亮度卡片的「屏幕信息」展开 / 收起按钮（3.18.0）。与音量卡片的
  // CMD_DISPLAY_VOLUME_EXPAND 同构：只是把展开出来的内容从「逐软件音量」换成
  //「每块屏的身份与能力信息」。
  CMD_DISPLAY_MONITOR_INFO_EXPAND = 184,
  // 闲置检测卡片（3.19.0）：四格动作 + 两个「应用」。
  // 与声音锁档位格同一约定：`命令 − 基址 = 档位下标`（格序与 idle_watch_math::Action 同序）。
  CMD_DISPLAY_IDLE_ACTION_FIRST = 185,  // = 关闭
  CMD_DISPLAY_IDLE_ACTION_LAST = 188,   // = 锁屏
  CMD_DISPLAY_IDLE_APPLY_MINUTES = 189,      // 「闲置时长」应用
  CMD_DISPLAY_IDLE_APPLY_DIM_PERCENT = 190,  // 「调低目标」应用

  // 性能监控页（3.20.0）。显示页用满到 190，这里从 191 起接着排。
  //
  // 号位本身无外部含义（不落盘、不出进程），但**必须**同时登记进 is_metrics_command，
  // 否则 dispatch_command 不会派发到 on_metrics_command —— 表现就是「点了没反应」，
  // 这是本项目反复记录的事故类型。
  CMD_METRICS_REFRESH = 191,               // 立即重读一拍（采样线程仍在按 1s 走，这里只是催一次重绘）
  CMD_METRICS_SELECT_CPU = 192,            // 榜单切到 CPU
  CMD_METRICS_SELECT_MEM = 193,            // 榜单切到内存
  CMD_METRICS_SELECT_GPU = 194,            // 榜单切到显卡
  CMD_METRICS_TOGGLE_GUARD = 195,          // 高温守卫总开关（「监控可手动关闭」）
  CMD_METRICS_TOGGLE_TRUST_ACPI = 196,     // 信任 ACPI 热区温度作为守卫判据（默认关）
  CMD_METRICS_APPLY_CPU_MAX = 197,         // 「CPU 温度上限」应用
  CMD_METRICS_APPLY_GPU_MAX = 198,         // 「GPU 温度上限」应用
  CMD_METRICS_APPLY_FAN_MAX = 199,         // 「风扇转速上限」应用
  CMD_METRICS_APPLY_NOTIFY_SEC = 200,      // 「提醒倒计时」应用
  CMD_METRICS_ACTION_HIBERNATE = 201,      // 越线动作：休眠
  CMD_METRICS_ACTION_SLEEP = 202,          // 越线动作：睡眠
  CMD_METRICS_TOGGLE_OVERLAY = 203,        // 贴底悬浮条开关
  CMD_METRICS_CANCEL_GUARD = 204,          // 取消在途的高温保护倒计时
  CMD_METRICS_TOGGLE_SAMPLING = 205,       // 旧页内「采集系统性能数据」开关（3.40.15 已移到设置页 CMD_SET_METRICS_PAGE）
  CMD_METRICS_TOGGLE_TASKBAR_TIP = 206,    // 悬停任务栏按钮时的占用提示（taskbarTipEnabled）
  CMD_METRICS_TOGGLE_TRAY_TIP = 207,       // 通知区第三方托盘图标也弹占用（trayIconTipEnabled）

  // 定时亮度卡片（3.22.0）。显示页 160..190 已满、191..207 被性能监控页占用，
  // 这里从 208 起接着排（仍是显示页命令：下面的 is_display_command 必须逐条登记，
  // 漏一条就是「点了没反应」——本项目反复记录的事故类型）。
  CMD_DISPLAY_BRIGHT_PLAN_TOGGLE_FORM = 208,  // 「新建」/「收起」表单
  CMD_DISPLAY_BRIGHT_PLAN_SAVE = 209,         // 保存表单
  CMD_DISPLAY_BRIGHT_PLAN_CANCEL = 210,       // 放弃本次编辑（收起表单）
  CMD_DISPLAY_BRIGHT_PLAN_PICK_TIME = 211,    // 「选择」：打开自绘时刻面板（target = 2）
  CMD_DISPLAY_BRIGHT_PLAN_TARGET = 212,       // 目标屏循环切换：全部屏 ↔ 各可用屏

  // 模态对话框
  CMD_DLG_CONFIRM = 70,
  CMD_DLG_CANCEL = 71,
  CMD_DLG_EXECUTE = 72,

  // 升级对话框（同属模态命令：打开时屏蔽底层命中）
  CMD_UPDATE_INSTALL = 73,  // 立即升级（下载 + 校验 + 自替换 + 重启）
  CMD_UPDATE_LATER = 74,    // 稍后（下载中禁用）
  CMD_UPDATE_SHOW = 75,     // 重新打开升级对话框（设置页「有新版本」入口，非模态命令）
};

// 唤醒页「每周」勾选：0=周日 … 6=周六。与计划中心的同名段语义一致，但**号位必须不同**：
// is_wake_command / on_plan_center_command 是按号段分派的 —— 共用号段会让唤醒页的勾选
// 被计划中心的处理器接走（表现为「点了没反应」）。声明在这里（而不是和 plan_* 段放一起）
// 是因为 is_wake_command 在本文件更早的位置就要用到它。
constexpr int kWakeWeekdayCmdBase = 101;
constexpr int kWakeWeekdayCount = 7;

inline Cmd wake_weekday_cmd(int index) {
  return static_cast<Cmd>(kWakeWeekdayCmdBase + index);
}

// 主页快捷预设（3.37.0）：快捷唤醒 / 快捷休眠 / 唤醒后保持清醒三段，各 6 个格子。
// `命令 − 基址 = 下标`，下标对应的标签与分钟数在 gui/home_presets.h。
// 30000 是下一个空段（29000 的截图覆盖层段用到 29048）。
constexpr int kHomeWakePresetCmdBase = 30000;
constexpr int kHomeHibPresetCmdBase = 30010;
constexpr int kHomeKeepPresetCmdBase = 30020;
constexpr int kHomePresetCount = 6;

inline Cmd home_wake_preset_cmd(int index) {
  return static_cast<Cmd>(kHomeWakePresetCmdBase + index);
}
inline Cmd home_hib_preset_cmd(int index) {
  return static_cast<Cmd>(kHomeHibPresetCmdBase + index);
}
inline Cmd home_keep_preset_cmd(int index) {
  return static_cast<Cmd>(kHomeKeepPresetCmdBase + index);
}
inline bool is_home_preset_command(int id) {
  return (id >= kHomeWakePresetCmdBase && id < kHomeWakePresetCmdBase + kHomePresetCount) ||
         (id >= kHomeHibPresetCmdBase && id < kHomeHibPresetCmdBase + kHomePresetCount) ||
         (id >= kHomeKeepPresetCmdBase && id < kHomeKeepPresetCmdBase + kHomePresetCount);
}

// 主页固定命令（含快捷唤醒 / 快捷休眠 / 保持清醒的预设格段）。
// dispatch_command 靠它把命中路由到 on_home_command；新增主页按钮漏登记会落到计划中心兜底，
// 实机表现是「有 hover、点下去没反应」。刻意逐项列出，不用闭区间（区间上界容易随新增命令漂移）。
inline bool is_home_command(int id) {
  return id == CMD_HOME_HIB30 || id == CMD_HOME_HIB60 || id == CMD_HOME_HIB120 ||
         id == CMD_HOME_SET_WAKE || id == CMD_HOME_NOW_HIB || id == CMD_HOME_NOW_SLEEP ||
         id == CMD_HOME_WAKE_8H || id == CMD_HOME_WAKE_TMR8 || id == CMD_HOME_WAKE_DISARM ||
         id == CMD_HOME_HERO_HIB30 || id == CMD_DISMISS_HIB_WARN || id == CMD_DISMISS_UNCLAIMED ||
         id == CMD_HOME_HIB_DISARM || id == CMD_HOME_KEEP_DISARM || is_home_preset_command(id);
}

// 导航 / 页面归属判定。
//
// 原先 dispatch_command 与 on_nav_command 各写一份导航命令区间比较，
// 加页面时漏改一处就会「点了没反应」——CMD_NAV_DISPLAY(7)
// 正好落在两个旧区间之外。改成显式谓词：新增页面时只在这里登记一次。
inline bool is_nav_command(int id) {
  return id == CMD_NAV_HOME || id == CMD_NAV_PLANS ||
         id == CMD_NAV_WAKE || id == CMD_NAV_PROGRAMS || id == CMD_NAV_SETTINGS ||
         id == CMD_NAV_DISPLAY || id == CMD_NAV_VOLUME || id == CMD_NAV_METRICS ||
         id == CMD_NAV_SCREENSHOT || id == CMD_NAV_KEYBOARD;
}

// 切页命令（不含折叠按钮）：切页后要把滚动偏移归零。
inline bool is_nav_page_command(int id) {
  return id == CMD_NAV_HOME || id == CMD_NAV_PLANS || id == CMD_NAV_WAKE ||
         id == CMD_NAV_PROGRAMS || id == CMD_NAV_SETTINGS || id == CMD_NAV_DISPLAY ||
         id == CMD_NAV_VOLUME || id == CMD_NAV_METRICS || id == CMD_NAV_SCREENSHOT ||
         id == CMD_NAV_KEYBOARD;
}

// 唤醒页命令。改成显式谓词而不是 `id >= CMD_WAKE_8H && id <= CMD_WAKE_COPY_CMD`：
// 闭区间上界写死会在新增命令时悄悄失效（新命令落在区间外 → dispatch_command 不派发 →
// 表现为「点了没反应」），CMD_NAV_DISPLAY 漏出旧区间就是同款事故。
inline bool is_wake_command(int id) {
  return id == CMD_WAKE_8H || id == CMD_WAKE_TMR8 || id == CMD_WAKE_DISARM ||
         id == CMD_WAKE_SET_HOURS || id == CMD_WAKE_SET_AT || id == CMD_WAKE_COPY_CMD ||
         id == CMD_WAKE_SET_KEEP || id == CMD_WAKE_REPEAT_ONCE || id == CMD_WAKE_REPEAT_DAILY ||
         id == CMD_WAKE_REPEAT_WEEKDAY || id == CMD_WAKE_REPEAT_WEEKLY ||
         (id >= kWakeWeekdayCmdBase && id < kWakeWeekdayCmdBase + kWakeWeekdayCount);
}

// 设置页固定命令。dispatch_command 靠它把命中路由到 on_settings_command。
//
// 不能写成 `id >= CMD_SET_AUTOSTART && id <= CMD_SET_CHECK_UPDATE`：上界 62 把
// 63–67 的远程能力开关排除在外。那些号位悬停照样高亮（命中表不看这个谓词），
// 点击却落到计划中心兜底，表现为「开关行有 hover、点击没反应」。
// 热键 / 键鼠锁定是另外的动态号段，不在这里 —— 塞进来会抢走它们自己的处理器。
inline bool is_settings_command(int id) {
  return id == CMD_SET_AUTOSTART || id == CMD_SET_TRAY_MIN || id == CMD_SET_REMIND ||
         id == CMD_SET_THEME_LIGHT || id == CMD_SET_THEME_DARK || id == CMD_SET_THEME_SYS ||
         id == CMD_SET_REMIND_LEAD || id == CMD_SET_PAIR_DEVICE || id == CMD_SET_DISABLE_REMOTE ||
         id == CMD_SET_HISTORY_TOGGLE || id == CMD_SET_POLL_INTERVAL ||
         id == CMD_SET_OPEN_PROGRAM_CONFIG || id == CMD_SET_CHECK_UPDATE ||
         id == CMD_SET_REMOTE_CAP_0 || id == CMD_SET_REMOTE_CAP_1 || id == CMD_SET_REMOTE_CAP_2 ||
         id == CMD_SET_REMOTE_CAP_3 || id == CMD_SET_REMOTE_CAP_4 || id == CMD_SET_PUSH_INTERVAL ||
         id == CMD_SET_METRICS_PAGE || id == CMD_SET_KEYBOARD_PAGE;
}

// 显示页的「逐行」命令段：每块屏一行亮度滑块、每个程序一行音量滑块 + 静音开关。
//
// 为什么另开段而不是复用 160+ 那几个号位：行是**动态数量**的（屏数、会话数都会变），
// 需要「行号 × 步长 + 槽位」的编码，且必须能被主窗口的 is_slider_command /
// is_display_command 认出来（否则点上去没反应）。16000 段原先被「全部屏 / 屏幕 N」
// 分段选择器占用，逐屏滑块上线后该选择器被删除，号段一并回收；这里按主窗口既有约定
// 另开 20000 / 21000 两段（kEditFrameCmdBase 17000、快捷面板 18000、浮层 19000 都已占用）。
constexpr int kDisplayRowCmdMax = 64;  // 行数上限（远超实际的屏数与在发声的会话数）

// 逐屏亮度行：一行一条滑块，步长 1。
constexpr int kDisplayBrightRowCmdBase = 20000;

inline Cmd display_bright_row_cmd(int row) {
  return static_cast<Cmd>(kDisplayBrightRowCmdBase + row);
}
inline bool is_display_bright_row_cmd(int id) {
  return id >= kDisplayBrightRowCmdBase && id < kDisplayBrightRowCmdBase + kDisplayRowCmdMax;
}
inline int display_bright_row_of(int id) { return id - kDisplayBrightRowCmdBase; }

// 软件音量行：一行两个槽位（滑块 + 静音开关），步长 2。
constexpr int kDisplayVolumeRowCmdBase = 21000;
constexpr int kDisplayVolumeRowStride = 2;
constexpr int kDisplayVolumeRowSlotSlider = 0;
constexpr int kDisplayVolumeRowSlotMute = 1;

inline Cmd display_volume_row_cmd(int row, int slot) {
  return static_cast<Cmd>(kDisplayVolumeRowCmdBase + row * kDisplayVolumeRowStride + slot);
}
inline bool is_display_volume_row_cmd(int id) {
  return id >= kDisplayVolumeRowCmdBase &&
         id < kDisplayVolumeRowCmdBase + kDisplayRowCmdMax * kDisplayVolumeRowStride;
}
inline int display_volume_row_of(int id) { return (id - kDisplayVolumeRowCmdBase) / kDisplayVolumeRowStride; }
inline int display_volume_slot_of(int id) { return (id - kDisplayVolumeRowCmdBase) % kDisplayVolumeRowStride; }

// ── 屏幕信息字段（3.18.1）──
//
// 屏幕信息块里的每个字段值都登记成**独立**的命中目标，纯粹给悬浮提示提供锚点
// （点击是空操作）。必须一格一号：window.cpp 的 WM_MOUSEMOVE 只在 hover_id **变化**时
// 才刷新提示文案与计时，若所有字段共用一个命令号，鼠标从一个字段移到另一个字段时
// hover_id 不变，提示会一直停在前一个字段的文案上 —— 而这一块恰好是「一列长得像、
// 只有个别值超长」的排版，等于提示永远对不上号。
//
// 号段 24000：23000 是全局热键行段，这是它之后的第一个空段。
constexpr int kMonitorInfoFieldCmdBase = 24000;
constexpr int kMonitorInfoFieldRowCount = 12;  // 与 display_page_math::kBrightnessInfoFieldRows 一致
constexpr int kMonitorInfoFieldMonitorMax = 8;  // 远超实际屏数

inline Cmd monitor_info_field_cmd(int monitor, int field) {
  return static_cast<Cmd>(kMonitorInfoFieldCmdBase + monitor * kMonitorInfoFieldRowCount + field);
}
inline bool is_monitor_info_field_cmd(int id) {
  return id >= kMonitorInfoFieldCmdBase &&
         id < kMonitorInfoFieldCmdBase + kMonitorInfoFieldMonitorMax * kMonitorInfoFieldRowCount;
}

// ── 性能监控页「占用前三」列表的行命令（3.20.0）──
//
// 一行一个槽位（行尾的「结束」按钮）。行是**动态数量**的（只有 0~3 行，取决于本机能否
// 读到进程占用），且行内目标要靠行下标换算回 PID —— 与计划列表行命令同一套约定。
//
// 号段 25000：已用段为 10000 / 12000 / 14000 / 15000 / 17000 / 18000 / 19000 / 20000 /
// 21000 / 23000 / 24000，25000 是下一个空段。
constexpr int kMetricsRowCmdBase = 25000;
constexpr int kMetricsRowCmdMax = 8;  // 远超实际行数（每榜 3 行）

inline Cmd metrics_row_cmd(int row) { return static_cast<Cmd>(kMetricsRowCmdBase + row); }
inline bool is_metrics_row_cmd(int id) {
  return id >= kMetricsRowCmdBase && id < kMetricsRowCmdBase + kMetricsRowCmdMax;
}
inline int metrics_row_of(int id) { return id - kMetricsRowCmdBase; }

// ── 定时亮度卡片（3.22.0）────────────────────────────────────────────────
//
// 重复方式四格：下标与 wake_repeat::Repeat 完全一致（0=一次性 1=每天 2=工作日 3=每周），
// 与计划中心同一约定 —— 分段索引到 Spec.mode 是一次 static_cast，不需要映射表。
// 号位紧接显示页命令 208..212 之后连续排列（213..216），周几七格随后（217..223）。
constexpr int kBrightPlanRepeatCmdBase = 213;
constexpr int kBrightPlanRepeatCount = 4;
constexpr int kBrightPlanWeekdayCmdBase = 217;  // 每周勾选：0=周日 … 6=周六
constexpr int kBrightPlanWeekdayCount = 7;

inline Cmd bright_plan_repeat_cmd(int index) {
  return static_cast<Cmd>(kBrightPlanRepeatCmdBase + index);
}
inline bool is_bright_plan_repeat_cmd(int id) {
  return id >= kBrightPlanRepeatCmdBase && id < kBrightPlanRepeatCmdBase + kBrightPlanRepeatCount;
}
inline int bright_plan_repeat_index_of(int id) { return id - kBrightPlanRepeatCmdBase; }

inline Cmd bright_plan_weekday_cmd(int index) {
  return static_cast<Cmd>(kBrightPlanWeekdayCmdBase + index);
}
inline bool is_bright_plan_weekday_cmd(int id) {
  return id >= kBrightPlanWeekdayCmdBase && id < kBrightPlanWeekdayCmdBase + kBrightPlanWeekdayCount;
}
inline int bright_plan_weekday_index_of(int id) { return id - kBrightPlanWeekdayCmdBase; }

// 定时亮度计划列表的行命令：一行一个槽位（行尾「删除」）。行是动态数量的，
// 与计划列表 / 性能榜单同一套「行号 × 步长 + 槽位」编码。
//
// 号段 27000：已用段见上面的清单（…25000 性能榜单 / 26000 输入锁），27000 是下一个空段。
// 上界用 bright_schedule::kMaxEntries 的**字面量 32**：本头不 include 纯逻辑层（命令号不该
// 依赖业务模型），两边因此各记一个数 —— 新增条目上限时务必同步这里。
constexpr int kBrightPlanRowCmdBase = 27000;
constexpr int kBrightPlanRowCmdMax = 32;

inline Cmd bright_plan_row_cmd(int row) { return static_cast<Cmd>(kBrightPlanRowCmdBase + row); }
inline bool is_bright_plan_row_cmd(int id) {
  return id >= kBrightPlanRowCmdBase && id < kBrightPlanRowCmdBase + kBrightPlanRowCmdMax;
}
inline int bright_plan_row_of(int id) { return id - kBrightPlanRowCmdBase; }

// 性能监控页命令判定。dispatch_command 靠它把命中路由到 on_metrics_command；
// 漏登记任何一条都表现为「点了没反应」（本项目反复记录的事故类型），因此这里刻意
// 逐条列出而不是写区间 —— 区间上界写死会在新增命令时悄悄失效。
inline bool is_metrics_command(int id) {
  return id == CMD_METRICS_REFRESH || id == CMD_METRICS_SELECT_CPU ||
         id == CMD_METRICS_SELECT_MEM || id == CMD_METRICS_SELECT_GPU ||
         id == CMD_METRICS_TOGGLE_GUARD || id == CMD_METRICS_TOGGLE_TRUST_ACPI ||
         id == CMD_METRICS_APPLY_CPU_MAX || id == CMD_METRICS_APPLY_GPU_MAX ||
         id == CMD_METRICS_APPLY_FAN_MAX || id == CMD_METRICS_APPLY_NOTIFY_SEC ||
         id == CMD_METRICS_ACTION_HIBERNATE || id == CMD_METRICS_ACTION_SLEEP ||
         id == CMD_METRICS_TOGGLE_OVERLAY || id == CMD_METRICS_CANCEL_GUARD ||
         id == CMD_METRICS_TOGGLE_SAMPLING || id == CMD_METRICS_TOGGLE_TASKBAR_TIP ||
         id == CMD_METRICS_TOGGLE_TRAY_TIP || is_metrics_row_cmd(id);
}

// 声音锁「响应速度」档位格：一格一个命令，命令号与档位下标同序。
// 提供「下标 → 命令」的换算（页面按语义下标画格），反向换算只在不需要知道档位语义的地方用
// （例如把 hover_id 换算成高亮格下标），因此这里不做档位枚举的依赖 —— ui_ids.h 不 include
// sound_lock_math.h，避免把「命令号」与「音频参数」两个概念焊死。
inline Cmd display_sound_lock_speed_cmd(int index) {
  return static_cast<Cmd>(CMD_DISPLAY_SOUND_LOCK_SPEED_FIRST + index);
}
inline bool is_display_sound_lock_speed_cmd(int id) {
  return id >= CMD_DISPLAY_SOUND_LOCK_SPEED_FIRST && id <= CMD_DISPLAY_SOUND_LOCK_SPEED_LAST;
}
inline int display_sound_lock_speed_index_of(int id) {
  return id - CMD_DISPLAY_SOUND_LOCK_SPEED_FIRST;
}

// 声音锁「峰值灵敏度」档位格（3.15.3）：与响应速度档位同一套约定（一格一个命令，
// 命令号与档位下标同序），同样不在 ui_ids.h 里依赖 sound_lock_math.h。
inline Cmd display_sound_lock_peak_cmd(int index) {
  return static_cast<Cmd>(CMD_DISPLAY_SOUND_LOCK_PEAK_FIRST + index);
}
inline bool is_display_sound_lock_peak_cmd(int id) {
  return id >= CMD_DISPLAY_SOUND_LOCK_PEAK_FIRST && id <= CMD_DISPLAY_SOUND_LOCK_PEAK_LAST;
}
inline int display_sound_lock_peak_index_of(int id) {
  return id - CMD_DISPLAY_SOUND_LOCK_PEAK_FIRST;
}

// 闲置检测的四格动作（3.19.0）：与声音锁档位格同一套约定（命令号与档位下标同序，
// 且 ui_ids.h 不 include idle_watch_math.h —— 序号语义由页面自己按语义下标取值）。
inline Cmd display_idle_action_cmd(int index) {
  return static_cast<Cmd>(CMD_DISPLAY_IDLE_ACTION_FIRST + index);
}
inline bool is_display_idle_action_cmd(int id) {
  return id >= CMD_DISPLAY_IDLE_ACTION_FIRST && id <= CMD_DISPLAY_IDLE_ACTION_LAST;
}
inline int display_idle_action_index_of(int id) { return id - CMD_DISPLAY_IDLE_ACTION_FIRST; }

// 显示页命令判定。改成显式谓词而不是 `id >= CMD_DISPLAY_REFRESH && id <= 上界`：
// 闭区间上界写死会在新增命令时悄悄失效（新命令落在区间外 → dispatch_command 不派发 →
// 表现为「点了没反应」），CMD_DISPLAY_VOLUME_EXPAND(171) 正好落在旧上界 170 之外。
inline bool is_display_command(int id) {
  return id == CMD_DISPLAY_REFRESH || id == CMD_DISPLAY_MUTE_TOGGLE ||
         id == CMD_DISPLAY_MONITOR_OFF || id == CMD_DISPLAY_MONITOR_ON ||
         id == CMD_DISPLAY_DIAGNOSE || id == CMD_DISPLAY_VOL_STEP_DOWN ||
         id == CMD_DISPLAY_VOL_STEP_UP || id == CMD_DISPLAY_VOL_SLIDER ||
         id == CMD_DISPLAY_VOLUME_EXPAND || id == CMD_DISPLAY_MONITOR_INFO_EXPAND ||
         id == CMD_DISPLAY_IDLE_APPLY_MINUTES || id == CMD_DISPLAY_IDLE_APPLY_DIM_PERCENT ||
         is_display_idle_action_cmd(id) ||
         id == CMD_DISPLAY_SOUND_LOCK_TOGGLE ||
         id == CMD_DISPLAY_SOUND_LOCK_LIMIT || id == CMD_DISPLAY_SOUND_LOCK_ATTACK ||
         id == CMD_DISPLAY_SOUND_LOCK_RECOVERY || is_display_sound_lock_speed_cmd(id) ||
         is_display_sound_lock_peak_cmd(id) || is_display_bright_row_cmd(id) ||
         is_display_volume_row_cmd(id) || is_monitor_info_field_cmd(id) ||
         // 定时亮度卡片（3.22.0）
         id == CMD_DISPLAY_BRIGHT_PLAN_TOGGLE_FORM || id == CMD_DISPLAY_BRIGHT_PLAN_SAVE ||
         id == CMD_DISPLAY_BRIGHT_PLAN_CANCEL || id == CMD_DISPLAY_BRIGHT_PLAN_PICK_TIME ||
         id == CMD_DISPLAY_BRIGHT_PLAN_TARGET || is_bright_plan_repeat_cmd(id) ||
         is_bright_plan_weekday_cmd(id) || is_bright_plan_row_cmd(id);
}

// 滑块拖拽目标：window.cpp 在 WM_LBUTTONDOWN 里据此进入拖拽态（并 SetCapture）。
// 软件音量行的静音开关不是滑块（走普通点击路径），因此这里按槽位筛掉它。
inline bool is_slider_command(int id) {
  if (id == CMD_DISPLAY_VOL_SLIDER) return true;
  if (id == CMD_DISPLAY_SOUND_LOCK_LIMIT) return true;  // 声音锁门限红线
  // 声音锁的两条自定义滑块（压低响应 / 恢复速度）：与门限红线同款拖动路径。
  if (id == CMD_DISPLAY_SOUND_LOCK_ATTACK || id == CMD_DISPLAY_SOUND_LOCK_RECOVERY) return true;
  if (is_display_bright_row_cmd(id)) return true;
  return is_display_volume_row_cmd(id) &&
         display_volume_slot_of(id) == kDisplayVolumeRowSlotSlider;
}

// 输入框外框点击聚焦：每个登记过的输入控件占一个槽位（原生 EDIT 与时间选择器 DTP 共用）。
// 原生控件比页面外框小一圈（否则会盖住自绘描边），空出来的边距会变成点击死区，
// 因此把外框也注册成命中目标，点上去就把焦点交给对应控件。
// 下标 ↔ 语义名的映射由 edit_fields 按登记顺序维护（unordered_map 顺序不稳定，不能用它）。
// 16000 段（显示页逐屏选择器）已随逐屏滑块上线而废弃，这里仍另开一段。
constexpr int kEditFrameCmdBase = 17000;
constexpr int kEditFrameCmdMax = 32;  // 远超实际输入框数量（当前 19 个）

inline Cmd edit_frame_cmd(int index) { return static_cast<Cmd>(kEditFrameCmdBase + index); }
inline bool is_edit_frame_cmd(int id) {
  return id >= kEditFrameCmdBase && id < kEditFrameCmdBase + kEditFrameCmdMax;
}
inline int edit_frame_index_of(int id) { return id - kEditFrameCmdBase; }

// 计划中心新建表单内的动态选项（原先写成 CMD_PLANS_CREATE+100+i 这类魔法偏移，
// 范围判断脆弱且可能与相邻枚举撞车，改为显式基址 + 计数）。
//
// 四段都挤在 130..147：这一段是 Cmd 枚举里 100..159 的空档，且必须避开 160+（显示页命令
// 从 160 开始）—— 落到 160+ 会被 is_display_command 吃掉，表现为「点了没反应」。
constexpr int kPlanKindCmdBase = 130;  // 0=休眠 1=睡眠 2=唤醒 3=启动软件 4=停止软件
constexpr int kPlanKindCount = 5;
constexpr int kPlanTriggerCmdBase = 135;  // 0=倒计时（分钟） 1=定点时刻
constexpr int kPlanTriggerCount = 2;
// 重复方式的下标与 wake_repeat::Repeat 完全一致（0=一次性 1=每天 2=工作日 3=每周），
// 于是「分段选择器索引 → Spec.mode」是一次 static_cast，不需要任何映射表。
constexpr int kPlanRepeatCmdBase = 137;
constexpr int kPlanRepeatCount = 4;
constexpr int kPlanWeekdayCmdBase = 141;  // 每周勾选：0=周日 … 6=周六
constexpr int kPlanWeekdayCount = 7;

// 「选择时刻」弹层内的格子命令（3.15.0）：编号语义收口在 gui/time_picker_math.h
// （0..23 时、24..35 分、36 = −1 分、37 = +1 分），这里只负责把它翻译成命令号。
// 号段选 15000（与 10000 行命令、12000 程序行、14000 软件选择行、17000 输入框外框都不冲突）。
constexpr int kTimePickerCmdBase = 15000;

inline Cmd time_picker_cmd(int index) {
  return static_cast<Cmd>(kTimePickerCmdBase + index);
}
inline bool is_time_picker_cmd(int id) {
  return id >= kTimePickerCmdBase && id < kTimePickerCmdBase + time_picker_math::kCmdCount;
}
inline int time_picker_index_of(int id) { return id - kTimePickerCmdBase; }

inline Cmd plan_kind_cmd(int index) { return static_cast<Cmd>(kPlanKindCmdBase + index); }
inline Cmd plan_trigger_cmd(int index) { return static_cast<Cmd>(kPlanTriggerCmdBase + index); }
inline Cmd plan_repeat_cmd(int index) { return static_cast<Cmd>(kPlanRepeatCmdBase + index); }
inline Cmd plan_weekday_cmd(int index) { return static_cast<Cmd>(kPlanWeekdayCmdBase + index); }

// 计划列表行内操作：每行 kRowCmdStride 个槽位。
// 0 = 预留（原先的「稍后提醒」占位图标已删除：scheduler 层没有对应语义，只画不注册命中的
//     死图标比没有更糟；将来真的接入「推迟 N 分钟」时再占用这个槽位）
// 1 = 删除该计划
constexpr int kRowCmdBase = 10000;
constexpr int kRowCmdStride = 2;
constexpr int kMaxVisibleRows = 200;

constexpr int kProgramRowCmdBase = 12000;
constexpr int kProgramRowCmdStride = 5;

inline Cmd program_row_cmd(int row, int slot) {
  return static_cast<Cmd>(kProgramRowCmdBase + row * kProgramRowCmdStride + slot);
}
inline bool is_program_row_cmd(int id) {
  return id >= kProgramRowCmdBase &&
         id < kProgramRowCmdBase + kMaxVisibleRows * kProgramRowCmdStride;
}
inline int program_row_index_of(int id) {
  return (id - kProgramRowCmdBase) / kProgramRowCmdStride;
}

constexpr int kProgramRowSlotSelect = 0;
constexpr int kProgramRowSlotStart = 1;
constexpr int kProgramRowSlotStop = 2;
constexpr int kProgramRowSlotToggle = 3;
constexpr int kProgramRowSlotDelete = 4;

// 流水线和节点列表按本帧可见行编码。每行最多四个命令。
constexpr int kPipelineRowCmdBase = 32000;
constexpr int kPipelineNodeRowCmdBase = 33000;
constexpr int kPipelineRowCmdStride = 4;
constexpr int kPipelineRowEdit = 0;
constexpr int kPipelineRowToggle = 1;
constexpr int kPipelineRowDelete = 2;
constexpr int kPipelineRowRun = 3;
constexpr int kPipelineNodeRowEdit = 0;
constexpr int kPipelineNodeRowUp = 1;
constexpr int kPipelineNodeRowDown = 2;
constexpr int kPipelineNodeRowDelete = 3;
inline Cmd pipeline_row_cmd(int row, int slot) {
  return static_cast<Cmd>(kPipelineRowCmdBase + row * kPipelineRowCmdStride + slot);
}
inline Cmd pipeline_node_row_cmd(int row, int slot) {
  return static_cast<Cmd>(kPipelineNodeRowCmdBase + row * kPipelineRowCmdStride + slot);
}
inline bool is_pipeline_row_cmd(int id) {
  return id >= kPipelineRowCmdBase && id < kPipelineRowCmdBase + kMaxVisibleRows * kPipelineRowCmdStride;
}
inline bool is_pipeline_node_row_cmd(int id) {
  return id >= kPipelineNodeRowCmdBase && id < kPipelineNodeRowCmdBase + kMaxVisibleRows * kPipelineRowCmdStride;
}
inline bool is_pipeline_command(int id) {
  return (id >= CMD_PROGRAMS_CONFIG && id <= CMD_PIPELINE_NODE_KIND_LAST) ||
         is_pipeline_row_cmd(id) || is_pipeline_node_row_cmd(id);
}

// 计划中心「目标软件」选择弹层：一行一条已托管的软件（点一行即选中并关闭弹层）。
// 复用原「关闭规则」行命令让出来的 14000 段（那段随该区块一起删除，号位回收）。
constexpr int kPlanProgramCmdBase = 14000;
inline Cmd plan_program_cmd(int row) {
  return static_cast<Cmd>(kPlanProgramCmdBase + row);
}
inline bool is_plan_program_cmd(int id) {
  return id >= kPlanProgramCmdBase && id < kPlanProgramCmdBase + kMaxVisibleRows;
}
inline int plan_program_index_of(int id) { return id - kPlanProgramCmdBase; }

inline Cmd row_cmd(int row, int slot) {
  return static_cast<Cmd>(kRowCmdBase + row * kRowCmdStride + slot);
}
inline bool is_row_cmd(int id) {
  return id >= kRowCmdBase && id < kRowCmdBase + kMaxVisibleRows * kRowCmdStride;
}
inline int row_index_of(int id) { return (id - kRowCmdBase) / kRowCmdStride; }

// 计划中心列表行内槽位含义（槽位 0 见上面「预留」那条：当前没有命令使用它）
constexpr int kRowSlotCancel = 1;

// ───────────────────────── 托盘动作 ─────────────────────────

// 随 kMsgTrayAction 投递：wParam = TrayAction，lParam = 可选整数参数（如休眠分钟数）。
enum class TrayAction : WPARAM {
  ToggleWindow = 1,
  ShowWindow = 2,
  QuickHibernate = 3,  // lParam = 分钟
  // 立即休眠 / 立即睡眠：直接进入 10 秒倒计时（不再有二次确认弹窗）。
  // 数值 4/5 是经 kMsgTrayAction 的 wParam 传递的线上约定，不要重排。
  NowHibernate = 4,
  NowSleep = 5,
  GotoWake = 6,
  GotoSettings = 7,
  Quit = 8,
  Refresh = 9,  // 请求重绘（request_refresh 的载体）
  CheckUpdate = 10,  // 托盘菜单「检查更新」
  // 托盘右键：在光标处弹出「快捷控制面板」（音量 / 静音 / 逐屏亮度 / 息屏·退出）。
  // 原右键菜单没有消失，改由面板底部的「更多 ⋯」按钮弹出（见 tray::popup_menu）。
  QuickPanel = 11,
};

// ───────────────────────── 快捷面板命令段 ─────────────────────────
//
// 面板是**第二个顶层窗口**，有自己的命中表与窗口过程，命令 ID 不能落在主窗口那些谓词
// （is_display_command / is_row_cmd / …）的区间里 —— 那些谓词是 dispatch_command 的
// 分派依据，混进同一段会让面板的命中被主窗口的分派逻辑吃掉（表现为「点了没反应」）。
// 这里另开 18000 段，主窗口的 dispatch_command 不认它，面板自己直接调
// commands 的 on_quick_panel_command。
constexpr int kQuickPanelCmdBase = 18000;
constexpr int kQuickPanelCmdMax = 16;

// 槽位编码（面板内部约定，与 quick_panel.cpp 的绘制顺序一一对应）。
constexpr int kQuickPanelSlotMute = 0;          // 静音开关（含左侧「静音」文案整块可点）
constexpr int kQuickPanelSlotMonitorOff = 1;    // 息屏（走 3 秒倒计时）
constexpr int kQuickPanelSlotQuit = 2;          // 退出软件（与托盘菜单「退出」同一条路径）
constexpr int kQuickPanelSlotMore = 3;          // 「更多 ⋯」→ 弹出原托盘菜单
constexpr int kQuickPanelSlotVolumeSlider = 4;  // 音量滑块
constexpr int kQuickPanelSlotBrightnessBase = 5;  // 5 + 行下标 = 第 i 行亮度滑块
constexpr int kQuickPanelBrightnessRows = 8;      // 逐屏滑块槽位上限（远超实际屏数）
// 声音锁：开关 + 门限红线。槽位紧接亮度段之后（5 + 8 = 13），kQuickPanelCmdMax 还剩 3 个。
constexpr int kQuickPanelSlotSoundLockToggle = 13;
constexpr int kQuickPanelSlotSoundLockLimit = 14;
// 截图（3.23.0）：面板电源行的第二格。15 是 kQuickPanelCmdMax(16) 之内的最后一个空位。
constexpr int kQuickPanelSlotScreenshot = 15;

inline Cmd quick_panel_cmd(int slot) { return static_cast<Cmd>(kQuickPanelCmdBase + slot); }
inline bool is_quick_panel_cmd(int id) {
  return id >= kQuickPanelCmdBase && id < kQuickPanelCmdBase + kQuickPanelCmdMax;
}
inline int quick_panel_slot_of(int id) { return id - kQuickPanelCmdBase; }
inline bool is_quick_panel_brightness_slot(int slot) {
  return slot >= kQuickPanelSlotBrightnessBase &&
         slot < kQuickPanelSlotBrightnessBase + kQuickPanelBrightnessRows;
}
inline int quick_panel_brightness_row_of(int slot) { return slot - kQuickPanelSlotBrightnessBase; }

// 滑块类命中：拖动由面板自己的窗口过程处理（与主窗口的 is_slider_command 平行）。
inline bool is_quick_panel_slider(int id) {
  if (!is_quick_panel_cmd(id)) return false;
  const int slot = quick_panel_slot_of(id);
  return slot == kQuickPanelSlotVolumeSlider || slot == kQuickPanelSlotSoundLockLimit ||
         is_quick_panel_brightness_slot(slot);
}

// ───────────────────────── 全局热键命令段（设置页，3.16.0）─────────────────
//
// 为什么必须另开段：设置页固定命令由 is_settings_command 逐条登记（50..67，含远程能力
// 63..67）。热键要「行号 × 槽位」的动态编码（8 个动作 × 4 槽 + 步进 + 恢复默认 + 总开关），
// 塞不进这段。漏登记进 is_hotkey_command 会落到计划中心兜底，表现为「点了没反应」。
//
// 号段选 23000：已用段为 10000（计划行）/ 12000（程序行）/ 14000（软件选择行）/
// 15000（时间选择）/ 17000（输入框外框）/ 18000（快捷面板）/ 19000（浮层）/
// 20000（逐屏亮度）/ 21000（逐软件音量），23000 是下一个空段。
constexpr int kHotkeyRowCmdBase = 23000;
constexpr int kHotkeyRowCmdStride = 4;
// 行数 = hotkey_math::kActionCount（3.23.0 起 8 个：音量/亮度 4 + 截图 4）。
// 但**两个页面各自展示一部分**：设置页只看前 4 个动作，截图页看后 4 个。
// 行命令的编号始终用「动作下标」编码，因此同一套录制状态机两个页面通用。
constexpr int kHotkeyRowCount = 8;
constexpr int kHotkeySettingsRowCount = 4;   // 音量页 / 显示页：音量上调/下调、亮度上调/下调
constexpr int kHotkeyScreenshotRowFirst = 4; // 截图页：截图/快速截图/贴图/显隐贴图
constexpr int kHotkeyScreenshotRowCount = 4;

// 行内槽位。三个触发器按钮**本身就是录制入口**（点一下 = 「把这条动作绑成这个触发器，
// 现在开始录组合键」），因此不再单列一个「触发方式选择器 + 录制」—— 那会让一行塞不下
// 四件东西（名字 / 绑定 / 选择器 / 按钮），窄窗口下必然挤成两行。
constexpr int kHotkeySlotTriggerUp = 0;    // 滚轮上：点击 = 选该触发器并进入录制
constexpr int kHotkeySlotTriggerDown = 1;  // 滚轮下：同上
constexpr int kHotkeySlotTriggerKey = 2;   // 键盘：同上
constexpr int kHotkeySlotClear = 3;        // 「清除」（置为未设置）

// 总开关、步进四格、恢复默认。放在行段**之后**（8 行 × 4 槽 = 23000..23031），
// 因此从 23032 起 —— 3.23.0 扩到 8 个动作时这三个号位整体后移过，
// 再扩动作数时**必须同步后移**，否则行命令会把开关/步进/恢复默认一起吃掉。
// 单个命令直接声明成 Cmd（而不是 int）：页面里 register_hit / draw_command_button 要的是
// Cmd，每次调用点写 static_cast 会把真正的取值淹没在噪音里。
constexpr Cmd kHotkeyToggleCmd = static_cast<Cmd>(23032);
constexpr int kHotkeyStepCmdBase = 23033;  // 4 格：`命令 − 基址 = 档位下标`
constexpr int kHotkeyStepCmdCount = 4;
constexpr Cmd kHotkeyResetCmd = static_cast<Cmd>(23037);

inline Cmd hotkey_row_cmd(int row, int slot) {
  return static_cast<Cmd>(kHotkeyRowCmdBase + row * kHotkeyRowCmdStride + slot);
}
inline bool is_hotkey_row_cmd(int id) {
  return id >= kHotkeyRowCmdBase &&
         id < kHotkeyRowCmdBase + kHotkeyRowCount * kHotkeyRowCmdStride;
}
inline int hotkey_row_of(int id) { return (id - kHotkeyRowCmdBase) / kHotkeyRowCmdStride; }
inline int hotkey_row_slot_of(int id) { return (id - kHotkeyRowCmdBase) % kHotkeyRowCmdStride; }

inline Cmd hotkey_step_cmd(int index) { return static_cast<Cmd>(kHotkeyStepCmdBase + index); }
inline bool is_hotkey_step_cmd(int id) {
  return id >= kHotkeyStepCmdBase && id < kHotkeyStepCmdBase + kHotkeyStepCmdCount;
}
inline int hotkey_step_index_of(int id) { return id - kHotkeyStepCmdBase; }

// 全局热键命令判定（行段 + 开关 + 步进 + 恢复默认）。
// dispatch_command 靠它把命中路由到 on_hotkey_command；漏登记就表现为「点了没反应」。
inline bool is_hotkey_command(int id) {
  return id == kHotkeyToggleCmd || id == kHotkeyResetCmd || is_hotkey_step_cmd(id) ||
         is_hotkey_row_cmd(id);
}

// ───────────────────────── 临时禁用鼠标 / 键盘命令段（设置页，3.21.0）─────────────────
//
// 为什么必须另开段：设置页固定命令由 is_settings_command 逐条登记，50..67 已放不下新的
// 一组槽位。这一组不需要「行号 × 步长」，但仍要独立号段 —— 否则它会被 dispatch_command
// 的兜底分支交给 on_plan_center_command，表现为「点了没反应」。
//
// 号段选 26000：已用段为 10000 / 12000 / 14000 / 15000 / 17000 / 18000 / 19000 / 20000 /
// 21000 / 23000（热键）/ 24000（屏幕信息字段）/ 25000（性能榜单行），26000 是下一个空段。
constexpr int kInputLockCmdBase = 26000;
constexpr int kInputLockCmdMax = 8;

constexpr int kInputLockSlotMouse = 0;     // 「禁用鼠标」开关（整行命中，与其它设置开关同款）
constexpr int kInputLockSlotKeyboard = 1;  // 「禁用键盘」开关
constexpr int kInputLockSlotApply = 2;     // 「应用」禁用时长（分钟）
constexpr int kInputLockSlotRelease = 3;   // 「立即解除」
constexpr int kInputLockSlotCancel = 4;    // 反悔窗口里的「取消」

inline Cmd input_lock_cmd(int slot) { return static_cast<Cmd>(kInputLockCmdBase + slot); }
inline bool is_input_lock_command(int id) {
  return id >= kInputLockCmdBase && id < kInputLockCmdBase + kInputLockCmdMax;
}
inline int input_lock_slot_of(int id) { return id - kInputLockCmdBase; }

// ───────────────────────── 置顶倒计时提醒浮层命令段 ─────────────────────────
//
// 浮层是**第三个顶层窗口**（与主窗口、托盘快捷面板并列），有自己的命中表与窗口过程。
// 与面板同规矩：命令 ID 不能落在主窗口任何谓词区间里（is_display_command / is_row_cmd /
// is_quick_panel_cmd …），那些谓词是 dispatch_command 的分派依据；混进同一段会让浮层的点击
// 被主窗口的分派逻辑吃掉（表现为「点了没反应」）。19000 段只被浮层自己与
// commands::on_power_alert_command 使用。
constexpr int kPowerAlertCmdBase = 19000;
constexpr int kPowerAlertCmdMax = 8;

constexpr int kPowerAlertSlotPrimary = 0;    // 主按钮：取消（倒计时）/ 取消计划（提醒）
constexpr int kPowerAlertSlotSecondary = 1;  // 次按钮：知道了（仅提醒态）

inline Cmd power_alert_cmd(int slot) { return static_cast<Cmd>(kPowerAlertCmdBase + slot); }
inline bool is_power_alert_cmd(int id) {
  return id >= kPowerAlertCmdBase && id < kPowerAlertCmdBase + kPowerAlertCmdMax;
}
inline int power_alert_slot_of(int id) { return id - kPowerAlertCmdBase; }

// ───────────────────────── 截图页命令段（3.23.0）─────────────────────────
//
// 为什么不复用设置域（50..63）：那 14 个号位早已占满（见热键段注释）。截图页要的号位
// 更多（后端 3 + 识别 3 + 格式 3 + 主题 3 + 模板 7 + 若干开关与按钮 ≈ 30 个），
// 必须另开段，并登记进 is_screenshot_page_command，否则 dispatch_command 不会派发。
//
// 号段选 28000：已用段为 10000 / 12000 / 14000 / 15000 / 17000 / 18000 / 19000 /
// 20000 / 21000 / 23000 / 24000 / 25000 / 26000 / 27000（贴图菜单），28000 是下一个空段。
constexpr int kScreenshotPageCmdBase = 28000;
constexpr int kScreenshotPageCmdMax = 48;

// 槽位编号（与 page_screenshot.cpp 的绘制顺序无关，只要求唯一）。
constexpr int kShotSlotCaptureNow = 0;   // 「立即截图」
constexpr int kShotSlotBackendAuto = 1;  // 自动（DXGI 失败回退 GDI，默认）
constexpr int kShotSlotBackendGdi = 2;
constexpr int kShotSlotBackendDxgi = 3;
constexpr int kShotSlotDetectFirst = 4;   // 4..6：整窗 / 控件 / UIA
constexpr int kShotSlotDetectCount = 3;
constexpr int kShotSlotFormatFirst = 8;   // 8..10：PNG / JPG / BMP
constexpr int kShotSlotFormatCount = 3;
constexpr int kShotSlotThemeFirst = 12;   // 12..14：跟随系统 / 亮 / 暗
constexpr int kShotSlotThemeCount = 3;
constexpr int kShotSlotTemplateFirst = 16;  // 16..22：7 种文件名模板
constexpr int kShotSlotTemplateCount = 7;
constexpr int kShotSlotQualityMinus = 24;
constexpr int kShotSlotQualityPlus = 25;
constexpr int kShotSlotAlsoSave = 26;
constexpr int kShotSlotExitAsk = 27;
constexpr int kShotSlotBlockFullscreen = 28;
constexpr int kShotSlotLongOnScroll = 35;  // 截图后滚动自动拼接（3.31.0）
constexpr int kShotSlotBrowseDir = 29;
constexpr int kShotSlotOpenDir = 30;
constexpr int kShotSlotResetDefaults = 31;
constexpr int kShotSlotPinTop = 32;     // 「贴图恒置顶」开关
constexpr int kShotSlotPinBorder = 34;  // 「贴图显示边框」开关（3.24.0）
// 长截图拼接策略（3.34.0）：顶部固定区检测 / 左右侧栏继承。
constexpr int kShotSlotStitchSticky = 36;
constexpr int kShotSlotStitchSide = 37;
constexpr int kShotSlotToolbarReset = 38;  // 「恢复默认工具栏」按钮（3.42.0）
// 文件名模板下拉：槽位 33 = 展开/收起按钮；16..22 原来的 7 个格子命令**保留为下拉项命令**
// （号位复用，避免动 kScreenshotPageCmdMax 与谓词；绘制侧不再画那 7 个并排格子）。
constexpr int kShotSlotTemplateDropdown = 33;

inline Cmd screenshot_page_cmd(int slot) {
  return static_cast<Cmd>(kScreenshotPageCmdBase + slot);
}
inline bool is_screenshot_page_command(int id) {
  return id >= kScreenshotPageCmdBase && id < kScreenshotPageCmdBase + kScreenshotPageCmdMax;
}
inline int screenshot_page_slot_of(int id) { return id - kScreenshotPageCmdBase; }

// ───────────────────────── 截图覆盖层命令段（3.23.0）─────────────────────────
//
// 覆盖层是**独立顶层窗口**（第四个，与主窗口 / 快捷面板 / 提醒浮层并列），有自己的
// 命中表与窗口过程，命令不经过主窗口的 dispatch_command。但它仍单独占一段：
// 万一将来把它接回主窗口、或与贴图窗口共用一套派发，混用号段就会变成静默失效。
constexpr int kScreenshotOverlayCmdBase = 29000;

constexpr int kOverlaySlotToolFirst = 0;   // 0..10：与 annot_math::Tool 的取值同序
constexpr int kOverlaySlotPointer = 11;    // 指针（选中 / 移动 / 调整）
constexpr int kOverlaySlotUndo = 12;
constexpr int kOverlaySlotRedo = 13;
constexpr int kOverlaySlotCopy = 14;
constexpr int kOverlaySlotSave = 15;
constexpr int kOverlaySlotPin = 16;
constexpr int kOverlaySlotClose = 17;
// 清空标注（3.35.0）：只有长截图工具条画它（覆盖层的 layout_toolbar 是显式 add 列表，
// 多了这个常量不会自动出现在覆盖层上）。撤销只能一步步退，「全部重来」需要它。
constexpr int kOverlaySlotClear = 18;
constexpr int kOverlaySlotColorFirst = 20;      // 20..28：9 个预设色
constexpr int kOverlaySlotColorCount = 9;
constexpr int kOverlaySlotThicknessFirst = 30;  // 30..34：5 档线宽
constexpr int kOverlaySlotThicknessCount = 5;
constexpr int kOverlaySlotDelete = 35;
// 贴图编辑模式专属（3.42.0）：裁切工具 + 「应用/取消裁切」+ 「完成（写回贴图）」。
constexpr int kOverlaySlotCrop = 36;
constexpr int kOverlaySlotCropApply = 37;
constexpr int kOverlaySlotCropCancel = 38;
constexpr int kOverlaySlotDone = 39;

inline Cmd overlay_cmd(int slot) { return static_cast<Cmd>(kScreenshotOverlayCmdBase + slot); }
inline bool is_overlay_command(int id) {
  return id >= kScreenshotOverlayCmdBase && id < kScreenshotOverlayCmdBase + 48;
}
inline int overlay_slot_of(int id) { return id - kScreenshotOverlayCmdBase; }

// ───────────────────────── 贴图窗口命令段（3.23.0）─────────────────────────
//
// 每张贴图都是独立的顶层窗口，右键菜单是原生 TrackPopupMenu，命令经 WM_COMMAND 回来。
// 一张贴图占 kPinCmdStride 个槽位，菜单项按下标取回（与计划行 same 套路）。
constexpr int kPinCmdBase = 27000;
constexpr int kPinCmdStride = 16;
constexpr int kPinMaxWindows = 32;

constexpr int kPinSlotCopy = 0;      // 复制到剪贴板
constexpr int kPinSlotSave = 1;      // 另存为
constexpr int kPinSlotTopmost = 2;   // 置顶开关
constexpr int kPinSlotReset = 3;     // 恢复 100% 缩放
constexpr int kPinSlotClose = 4;     // 关闭这一张
constexpr int kPinSlotCloseAll = 5;  // 关闭全部
constexpr int kPinSlotAlphaDown = 6; // 更透明
constexpr int kPinSlotAlphaUp = 7;   // 更不透明
constexpr int kPinSlotEdit = 8;      // 编辑（标注 + 裁切，3.42.0）
constexpr int kPinSlotBorder = 9;    // 显示 / 隐藏悬停高亮边框（3.42.x）

inline Cmd pin_cmd(int index, int slot) {
  return static_cast<Cmd>(kPinCmdBase + index * kPinCmdStride + slot);
}
inline bool is_pin_command(int id) {
  return id >= kPinCmdBase && id < kPinCmdBase + kPinMaxWindows * kPinCmdStride;
}
inline int pin_index_of(int id) { return (id - kPinCmdBase) / kPinCmdStride; }
inline int pin_slot_of(int id) { return (id - kPinCmdBase) % kPinCmdStride; }

// ───────────────────────── 工具栏设置页命令段（3.42.0）─────────────────────────
//
// 截图页「工具栏」分组里每一行（一个可配项）占 kToolbarCmdStride 个槽位：
//   toggle 显示开关 / record 录制快捷键 / clear-key 清除快捷键 / up 上移 / down 下移 /
//   drag 拖拽手柄（只用于命中与拖拽定位，dispatch 不处理）。
// 段基址取 35000（其余段最大到 33000 的流水线节点），与贴图 / 截图页 / 覆盖层段不重叠。
constexpr int kToolbarCmdBase = 35000;
constexpr int kToolbarCmdStride = 8;
constexpr int kToolbarMaxItems = 32;  // 与 shot_toolbar_config::kItemCount（21）留余量
constexpr int kToolbarSlotToggle = 0;
constexpr int kToolbarSlotRecord = 1;
constexpr int kToolbarSlotClearKey = 2;
constexpr int kToolbarSlotUp = 3;
constexpr int kToolbarSlotDown = 4;
constexpr int kToolbarSlotDrag = 5;

inline Cmd toolbar_item_cmd(int index, int slot) {
  return static_cast<Cmd>(kToolbarCmdBase + index * kToolbarCmdStride + slot);
}
inline bool is_toolbar_command(int id) {
  return id >= kToolbarCmdBase && id < kToolbarCmdBase + kToolbarMaxItems * kToolbarCmdStride;
}
inline int toolbar_index_of(int id) { return (id - kToolbarCmdBase) / kToolbarCmdStride; }
inline int toolbar_slot_of(int id) { return (id - kToolbarCmdBase) % kToolbarCmdStride; }

// ───────────────────────── 数据页命令段（3.43.0）─────────────────────────
//
// 分两段（都落在 22000 附近，其余段最大到 35000 的工具栏、20000/21000 的显示行段，不重叠）：
//   · kDataPageCmdBase 起 12 个固定槽位：四档布局、四档区间、刷新、重置今日、
//     「今日鼠标点击」KPI 卡片（悬浮细分浮卡的锚点，点击不做任何事）、
//     近期活动折线图的绘图区（悬浮数据点浮卡的锚点，点击不做任何事）；
//   · kDataKeyCmdBase 起 128 个槽位：**每个键帽一个命中目标**（悬浮提示用，点击不做任何事）。
//     键帽必须进命中表，否则「鼠标停在键帽上」无从判定 —— 页面拿不到光标坐标（绘制帧不做
//     系统调用），hover 只能来自命中表。
// 键帽槽位注册后点上去会派发命令，因此 on_data_command 必须认下这一整段（什么都不做），
// 否则会落到计划中心的兜底分支。
//
// 布局槽位（0..3）与 keyboard_heat::Layout 的**落盘下标同序**：104 = 0、87 = 1、60 = 2、
// 68% = 3（新增档追加在末尾，0/1/2 的含义不可重排 —— 用户 config.toml 里已经存着档位）。
// 分段选择器里四格的**显示顺序**是 104 / 87 / 68% / 60（按大小递减），与槽位号不同序，
// 页面按下标数组显式传槽位（见 page_keyboard.cpp）。
constexpr int kDataPageCmdBase = 22000;
constexpr int kDataPageSlotLayout104 = 0;
constexpr int kDataPageSlotLayout87 = 1;
constexpr int kDataPageSlotLayout60 = 2;
constexpr int kDataPageSlotLayout68 = 3;
constexpr int kDataPageSlotRangeToday = 4;
constexpr int kDataPageSlotRangeWeek = 5;
constexpr int kDataPageSlotRangeMonth = 6;
constexpr int kDataPageSlotRangeYear = 7;
constexpr int kDataPageSlotRefresh = 8;
constexpr int kDataPageSlotResetToday = 9;
// 「今日鼠标点击」KPI 卡：只用于悬浮细分浮卡（各按键名 + 次数），点击无动作。
constexpr int kDataPageSlotClicksCard = 10;
// 近期活动折线图的绘图区：只用于悬浮数据点浮卡（时间标签 + 按键数），点击无动作。
// 整块绘图区一个槽位就够 —— 命中表只回答「在不在绘图区里」，「最近的那个数据点」由
// stats_daily::nearest_point_index 按光标横向相对位置算（点沿 X 轴等距，见那里的注释）。
constexpr int kDataPageSlotChart = 11;
constexpr int kDataPageSlotCount = 12;

constexpr int kDataKeyCmdBase = 22100;
// 104 键布局最多 104 个键帽（含 gap 占位不注册），留到 128 足够。
constexpr int kDataKeyCmdMax = 128;

inline Cmd data_page_cmd(int slot) { return static_cast<Cmd>(kDataPageCmdBase + slot); }
inline Cmd data_key_cmd(int index) { return static_cast<Cmd>(kDataKeyCmdBase + index); }
inline bool is_data_page_slot_cmd(int id) {
  return id >= kDataPageCmdBase && id < kDataPageCmdBase + kDataPageSlotCount;
}
inline bool is_data_key_cmd(int id) {
  return id >= kDataKeyCmdBase && id < kDataKeyCmdBase + kDataKeyCmdMax;
}
inline bool is_data_command(int id) { return is_data_page_slot_cmd(id) || is_data_key_cmd(id); }
inline int data_key_index_of(int id) { return id - kDataKeyCmdBase; }

}  // namespace gui
