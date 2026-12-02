// Win32 主窗口：左侧导航（主页/计划/唤醒/设置）+ 内容区 + 模态对话框 + Toast。
// 直连 SchedulerApp / power / timeutil / device_auth，不经 HTTP。
#pragma once

#include <cstdint>
#include <functional>
#include <string>

namespace scheduler {
class SchedulerApp;
}

namespace gui {

// 运行上下文（由 main.cpp 组装）。
struct GuiContext {
  scheduler::SchedulerApp* app = nullptr;
  // --tray：启动即隐藏主窗口，只留托盘图标。托盘注册失败时会自动回退为显示窗口。
  bool start_hidden = false;

  // --updated：由升级后自动重启的新进程带上，用于提示「已升级到 vX」。
  bool updated = false;

  // ── 调试开关（4K 适配验证用，无 4K 真机时在 1080p 上模拟高 DPI）──
  // --force-dpi=N：强制按 N DPI 渲染（96/120/144/192/240…），0 表示自动。
  unsigned force_dpi = 0;
  // --screenshot=path：离屏渲染一帧存 PNG 后立即退出（不创建窗口、不进消息循环）。
  std::string screenshot_path;
  // --screenshot-page=NAME：配合 --screenshot 指定拍哪一页
  // （home / plans / wake / programs / display / settings，缺省 home）。
  // 离屏路径不创建窗口、点不了导航，这是验证「唤醒页这类固定布局页有没有被裁掉」
  // 的唯一入口；无法识别的名字会直接报错退出，不静默拍首页。
  std::string screenshot_page;
  // --screenshot-scroll=N：配合 --screenshot，把页面滚动偏移设为 N 个逻辑单位后再渲染。
  // 为什么需要它：离屏路径没法滚轮，内容超出一屏的页面（设置 / 显示 / 计划中心 / 性能监控）
  // 下半部分在截图里**永远看不到**，「上半部分没问题」于是被当成「整页没问题」。
  int screenshot_scroll = 0;
  // --capture-test=PATH：抓一次全屏（按配置里的后端）存 PNG 后退出，用于在**没有人**
  // 的情况下验收抓屏链路（capture → GDI+ 编码 → 磁盘）。离屏渲染验收的是 UI，
  // 而抓屏/编码这两段平时只能靠人手截图触发 —— 那正是最容易在换了机器 / 换了
  // 缩放比例后悄悄失效的地方（例如 DXGI 在 RDP 下必然失败）。
  std::string capture_test_path;
  // --debug-glyphs=PATH：把截图工具栏的 18 个图标离屏画成一张对照图后退出。
  // 工具栏只在「已拖出选区」时出现，自动化里点不出来；图标画错时这是唯一能快速自检的入口。
  std::string debug_glyphs_path;
  // --debug-snap：元素识别自检。会建一个**与截图覆盖层同款**的置顶全屏窗口，再让 snap 去找
  // 光标下的窗口并打印三档结果。之所以必须在这样的窗口显示期间测：3.23.0 的「三档全不生效」
  // 正是因为 WindowFromPoint 命中了这个置顶窗口自己 —— 不在它显示时测就复现不出来。
  bool debug_snap = false;
  // --simulate-dpi-change=N：窗口显示后模拟一次 DPI 切到 N（走完整 WM_DPICHANGED 链路）。
  unsigned simulate_dpi_change = 0;
  // --paint-stress=N：截图模式下额外多渲染 N 帧，用于观察 GDI 对象是否泄漏。
  int paint_stress = 0;

  // --debug-no-suspend[=N]：调试干跑。进程级禁止真正挂起（power_remind::dry_run），
  // N > 0 时启动后立刻按「远程指令」语义起一次 N 秒倒计时，用于验证置顶浮层
  // —— 这是唯一可行的验证入口：--screenshot 离屏路径不创建窗口，拍不到浮层；
  // 真机倒计时又必须点按钮或等远程指令。此时应同时 --tray 启动（主窗口不显示，
  // 才走「浮层」这条路径），main.cpp 会把 start_hidden 一起置上。
  int debug_no_suspend_sec = 0;

  // --debug-idle=N：把闲置阈值临时改成 N 秒（启动后立刻生效），用于在几分钟内验证全链路
  // （真实默认值是 10 分钟）。0 = 不覆盖。
  int debug_idle_sec = 0;
  // --debug-no-lock：锁屏干跑（power::set_lock_dry_run）——倒计时与播报照常，但不真的锁屏，
  // 免得验证闲置链路时每次都被锁在外面输密码。
  bool debug_no_lock = false;

  // --debug-thermal=N：高温守卫干跑（强制越线 + 放行门控 + 倒计时 N 秒）。
  // 0 = 关闭。main.cpp 会同时置上 power_remind::set_dry_run(true)，因此不会真的休眠。
  int debug_thermal_sec = 0;

  // --debug-overlay：贴底悬浮条强制展开并显示。
  // 展开形态的触发条件是鼠标移入，离屏截图 / 自动化里做不到 ——
  // 没有这条开关，展开形态的行布局与命中区就永远不会被验收。
  bool debug_overlay = false;

  // --debug-tip=NAME：强制显示「悬停任务栏按钮」的占用提示（用给定的应用名）。
  // 同样是因为那个手势在离屏截图 / 自动化里做不到。空 = 关闭。
  std::string debug_tip_name;

  // --debug-uia-trace：把悬停检测每一拍看到的 UIA 原始数据写进
  // <app_data>\uia_trace.log（名字 / 类名 / AutomationId / 是否在通知区 / 矩形 / 分类 /
  // 能否映射到进程）。给「光标下那个元素在无障碍树里到底是什么」这类只能在用户机器上
  // 取到的问题留一条通道 —— 它会顺带把检测线程拉起来，配置里开关关着也能用。
  bool debug_uia_trace = false;
};

// 创建窗口并进入消息循环（阻塞直到退出）。返回进程退出码。
int run(GuiContext ctx);

// --debug-kill=PID：用与界面**完全相同**的一条链路（query_process → evaluate_kill →
// request_kill → 取回结果）结束一个进程，并把每一步的结论打到 stderr。
// 返回 0 = 已结束；1 = 被拒 / 失败 / 超时。
//
// 为什么需要这个入口：结束进程是**不可逆**动作，而这条链路平时只能靠人手点按钮触发。
// 「看着按钮是灰的」证明不了判定真的生效 —— 误杀一次就是别人的工作丢失，
// 因此这里给它一个可重复、可脚本化的验证入口（与 --debug-idle 同一类做法）。
int debug_kill_probe(unsigned long pid);

// 线程安全的 UI 请求接口（供 http 轮询线程调用）：
// 请求主窗口刷新（计划被远程指令改动后）。
void request_refresh();

// 请求退出程序（同托盘菜单「退出」；快捷面板的「退出软件」按钮也走这里）。
// 只投递消息，销毁窗口与结束消息循环仍在 UI 线程完成。
void request_quit();

// Toast 通知（线程安全）。tone: info|success|caution|danger|accent。
void toast(const std::string& text, const std::string& tone = "info");

}  // namespace gui
