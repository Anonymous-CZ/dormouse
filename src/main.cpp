// dormouse C++ 入口：CLI 解析 -> 设备身份 -> 调度线程 -> GUI。
//
// 调试开关（--debug-keep-awake=N）：不启动 GUI，只在主线程保持清醒 N 秒后退出，
// 用于在没有真实「休眠 → RTC 唤醒」条件的机器上验证保持清醒请求是否真的下发
// （运行期间 `powercfg /requests` 的 SYSTEM 段应出现本进程）。
// 默认无参数启动 GUI（与 Rust 版一致）。
//
// 发布构建使用 Windows GUI 子系统（CMake 的 DORMOUSE_GUI_SUBSYSTEM，默认 ON）：
// 双击启动不再弹出控制台黑框。代价是进程默认没有 stdout/stderr，所以凡是需要
// 文本输出的路径（--help / --version / 参数错误）先调 ensure_console()
// 追加一个控制台，再把 CRT 的 stdout/stderr 重新指向 CONOUT$。
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>  // CommandLineToArgvW（GUI 子系统自行取参）
#include <tlhelp32.h>  // 单实例检查：列出同名进程的完整路径
#endif

#include "device_auth.h"
#include "power.h"
#include "power_remind.h"
#include "resource_diagnostics.h"
#include "scheduler.h"
#include "version.h"

#if !defined(DORMOUSE_NO_GUI)
#include "gui/window.h"
#endif

namespace {

#if defined(_WIN32)
// 宽字符命令行参数 -> UTF-8（GUI 子系统下拿不到 CRT 的 argv，需自行解析）。
std::string wide_to_utf8(const wchar_t* ws) {
  if (ws == nullptr) {
    return {};
  }
  int len = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
  if (len <= 1) {
    return {};
  }
  std::string out(static_cast<size_t>(len - 1), '\0');
  WideCharToMultiByte(CP_UTF8, 0, ws, -1, &out[0], len, nullptr, nullptr);
  return out;
}

// GUI 子系统下进程没有控制台，printf/fprintf 会静默丢弃。按需挂载一个：
//   - 由终端启动：AttachConsole(ATTACH_PARENT_PROCESS)，输出并入调用方的终端；
//   - 双击启动：AllocConsole() 开一个新控制台以显示帮助或错误信息。
// 之后把 CRT 的 stdout/stderr（以及 Win32 标准句柄）重新指向 CONOUT$，
// 这样 printf / std::cout 恢复工作。GUI 模式不调用，因此不会闪黑框。
void ensure_console() {
  if (GetConsoleWindow() != nullptr) {
    return;  // 已有控制台（继承了父进程句柄 / 宿主已提供）
  }
  if (AttachConsole(ATTACH_PARENT_PROCESS) == 0) {
    AllocConsole();
  }
  // freopen 会重开 CONOUT$ 并刷新 CRT FILE* 内部句柄；SetStdHandle 同步 Win32 层。
  std::freopen("CONOUT$", "w", stdout);
  std::freopen("CONOUT$", "w", stderr);
  std::freopen("CONIN$", "r", stdin);
  HANDLE out = CreateFileW(L"CONOUT$", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, 0, nullptr);
  if (out != INVALID_HANDLE_VALUE) {
    SetStdHandle(STD_OUTPUT_HANDLE, out);
    SetStdHandle(STD_ERROR_HANDLE, out);
  }
  // 关掉缓冲：避免日志滞留在缓冲区，进程被 Ctrl+C / 退出时丢尾。
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  std::setvbuf(stderr, nullptr, _IONBF, 0);
}
#else
inline void ensure_console() {}
#endif  // _WIN32

void print_help() {
  std::printf(
      "睡鼠管家 v%s —— Windows 电源与定时计划管家\n"
      "\n"
      "用法: dormouse.exe [选项]\n"
      "\n"
      "选项:\n"
      "  --tray               启动即隐藏到托盘（仅 GUI 模式）\n"
      "  --updated            内部使用：升级后自动重启时带上，用于提示已升级\n"
      "  --help               显示帮助\n"
      "  --version            显示版本\n"
      "\n"
      "高 DPI 调试选项（用于在没有 4K 显示器的机器上验证缩放）:\n"
      "  --force-dpi=N            强制按 N DPI 渲染（96/120/144/192/240）\n"
      "  --screenshot=PATH        离屏渲染一帧存 PNG 后退出（不显示窗口）\n"
      "  --screenshot-page=NAME   配合 --screenshot 指定页面：home/plans/wake/\n"
      "                           programs/display/settings/metrics（缺省 home）\n"
      "  --screenshot-scroll=N    配合 --screenshot，把页面滚动偏移设为 N 后再渲染\n"
      "                           （否则超出一屏的页面下半部分拍不到）\n"
      "  --paint-stress=N         配合 --screenshot，多渲染 N 帧观察 GDI 对象泄漏\n"
      "  --simulate-dpi-change=N  窗口显示后模拟 DPI 切到 N（走完整切换链路）\n"
      "  --debug-keep-awake=N     保持清醒（阻止空闲睡眠）N 秒后退出，不启动 GUI；\n"
      "                           运行期间 powercfg /requests 的 SYSTEM 段应出现本进程\n"
      "  --debug-no-suspend[=N]   干跑：任何路径都不真的挂起系统；给 N 则在启动后按\n"
      "                           「远程指令」语义起一次 N 秒倒计时用于验证置顶提醒浮层\n"
      "  --debug-idle=N           闲置检测阈值临时改为 N 秒（验证用；不足 1 分钟按 1 分钟计，\n"
      "                           不落盘）\n"
      "  --debug-no-lock          闲置锁屏干跑：倒计时与提示照常，但不真的锁屏\n"
      "  --debug-kill=PID         用界面同一条链路结束该进程（query_process → 安全判定 →\n"
      "                           结束），逐步结果打到 stderr。用于验证强杀判据与宽限期；\n"
      "                           退出码 0 = 已结束，1 = 被拒 / 失败\n"
      "  --debug-thermal=N        高温守卫干跑：强制判定越线、放行保持清醒门控、倒计时改为\n"
      "                           N 秒（仍会先走真实的 10 秒越线确认）。隐含 --debug-no-suspend，\n"
      "                           不会真的休眠。用于验收「越线 → 倒计时 → 先清保持清醒 → 动作」\n"
      "  --debug-overlay          贴底悬浮条强制展开并显示（展开形态平时只由鼠标移入触发，\n"
      "                           离屏截图与自动化里碰不到它，没有这条开关就不会被验收过）\n"
      "  --debug-tip=NAME         按给定应用名强制显示「悬停任务栏图标」的占用提示。\n"
      "                           同理：那个手势截图路径做不到，不给这条开关就验不了\n"
      "  --debug-uia-trace        把悬停检测每一拍看到的无障碍树原始数据（元素类型 / 类名 /\n"
      "                           名字 / AutomationId / 是否在通知区 / 是否在右键菜单 / 矩形 /\n"
      "                           分类 / 能否映射到进程）追加到 <app_data>\\uia_trace.log 并打到\n"
      "                           stderr；光标没被判成「在任务栏上」时还会记下光标处的 Win32\n"
      "                           窗口链（类名 / 属主 pid / 是否属于 explorer），卡片因右键或\n"
      "                           菜单展开而收起时也会记一行。给「光标下的元素到底是什么」\n"
      "                           这类只能在用户机器上取到的问题留通道\n"
      "  --debug-resource[=N]     正常运行并按 N 秒间隔记录进程资源到\n"
      "                           <app_data>\\resource_diagnostics.csv（缺省 5 秒）\n"
      "\n"
      "示例:\n"
      "  dormouse.exe                       （默认启动图形界面）\n"
      "  dormouse.exe --force-dpi=192       （在 1080p 屏上模拟 200%% 缩放）\n"
      "  dormouse.exe --force-dpi=192 --screenshot=out.png\n",
      DORMOUSE_VERSION);
}

}  // namespace

#if !defined(DORMOUSE_NO_GUI)
namespace {

// 抢单实例锁。已经有一个在跑 → 列出它的完整路径并返回 false。
//
// 用 `Local\` 前缀：同一台机器上的多用户会话各跑各的（各自装各自的钩子），互不干扰。
// 句柄故意不释放 —— 活到进程退出，系统回收。
//
// wait_for_previous（升级重启时传 true）：自替换是「旧进程把自身改名 dormouse.old.exe →
// 新文件顶上 → 启动新进程 → 旧进程才退出」，这段时间互斥体仍被旧进程持有，而旧进程的
// 映像名已经不是 dormouse.exe，按名字枚举不到它 —— 于是新进程弹出一个「已经在运行」、
// 里面只有「未能读取到进程路径」的框，升级后看起来像启动失败。升级重启必须先等旧进程
// 收尾，不能把自己人当第二个实例拦下来。
bool acquire_single_instance(bool wait_for_previous) {
  static HANDLE instance_mutex = nullptr;
  constexpr int kWaitAttempts = 100;  // 100 × 150ms = 15s，足够旧进程退出与清理
  const int attempts = wait_for_previous ? kWaitAttempts : 1;
  for (int attempt = 0; attempt < attempts; ++attempt) {
    if (attempt > 0) ::Sleep(150);
    HANDLE mutex = ::CreateMutexW(nullptr, TRUE, L"Local\\dormouse.instance.v1");
    if (mutex == nullptr) return true;  // 建不出来就放行：能用比拦住重要
    if (::GetLastError() != ERROR_ALREADY_EXISTS) {
      instance_mutex = mutex;  // 故意不放：活到进程退出，系统回收
      return true;
    }
    // 只是拿到了已有互斥体的引用、没有所有权：关掉自己的句柄再重试，否则会一直持有它。
    ::CloseHandle(mutex);
  }

  std::wstring list;
  HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snap != INVALID_HANDLE_VALUE) {
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (::Process32FirstW(snap, &pe)) {
      do {
        // 必须同时认 paired 版：两个变体共用同一把单实例锁，只匹配 dormouse.exe 会让
        // paired 用户永远看到「未能读取到进程路径」（它跑的进程名是 dormouse-paired.exe）。
        const bool same_app = ::_wcsicmp(pe.szExeFile, L"dormouse.exe") == 0 ||
                              ::_wcsicmp(pe.szExeFile, L"dormouse-paired.exe") == 0;
        if (!same_app) continue;
        if (pe.th32ProcessID == ::GetCurrentProcessId()) continue;
        std::wstring path = pe.szExeFile;
        // QUERY_LIMITED_INFORMATION 对提权进程也够拿路径（不需要 PROCESS_VM_READ）。
        HANDLE proc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
        if (proc != nullptr) {
          wchar_t buf[MAX_PATH * 2] = {0};
          DWORD size = static_cast<DWORD>(sizeof(buf) / sizeof(buf[0]));
          if (::QueryFullProcessImageNameW(proc, 0, buf, &size)) path = buf;
          ::CloseHandle(proc);
        }
        if (!list.empty()) list += L"\n";
        list += L"    • " + path + L"（PID " + std::to_wstring(pe.th32ProcessID) + L"）";
      } while (::Process32NextW(snap, &pe));
    }
    ::CloseHandle(snap);
  }

  std::wstring msg = L"睡鼠管家已经在运行：\n\n";
  msg += list.empty() ? L"    （未能读取到进程路径）" : list;
  msg += L"\n\n全局热键与截图用的是进程级钩子和系统级热键，两个实例会各自装钩、互抢按键 ——\n"
         L"表现为「热键时灵时不灵」「截图重复弹出」。\n\n"
         L"请先关闭上面那个进程再启动本程序（若是开机自启的旧副本，请替换或移除该项）。";
  ::MessageBoxW(nullptr, msg.c_str(), L"睡鼠管家已在运行", MB_OK | MB_ICONINFORMATION);
  return false;
}

}  // namespace
#endif

// 真正的程序逻辑（与入口点解耦：console 子系统走 main，GUI 子系统走 WinMain/wWinMain）。
int run_cli(int argc, char** argv) {
  bool start_tray = false;
  bool updated = false;
  unsigned force_dpi = 0;
  unsigned simulate_dpi_change = 0;
  int paint_stress = 0;
  int debug_keep_awake_sec = 0;
  int debug_no_suspend_sec = 0;
  bool debug_no_suspend = false;
  int debug_idle_sec = 0;
  bool debug_no_lock = false;
  std::string screenshot_path;
  std::string screenshot_page;
  std::string capture_test_path;
  std::string debug_glyphs_path;
  bool debug_snap = false;
  int screenshot_scroll = 0;
  unsigned long debug_kill_pid = 0;
  int debug_thermal_sec = 0;
  bool debug_overlay = false;
  std::string debug_tip_name;
  bool debug_uia_trace = false;
  int debug_resource_sec = 0;

  for (int i = 1; i < argc; ++i) {
    std::string arg = argv[i];
    if (arg == "--help" || arg == "-h" || arg == "/?") {
      ensure_console();
      print_help();
      return 0;
    }
    if (arg == "--version" || arg == "-v") {
      ensure_console();
      std::printf("睡鼠管家 %s\n", DORMOUSE_VERSION);
      return 0;
    }
    if (arg == "--tray") {
      start_tray = true;
      continue;
    }
    if (arg == "--updated") {
      // 内部参数：升级流程自动重启新二进制时带上，用于给一次「已升级」提示。
      updated = true;
      continue;
    }
    if (arg == "--wake-ack") {
      // 内部参数：任务计划程序的「唤醒计算机运行此任务」到点后执行本程序时带上。
      // 真正起作用的是「任务存在且勾了 WakeToRun」这件事本身（只有它才会让系统设置
      // 硬件 RTC 闹钟）—— 用户态定时器唤不醒休眠中的机器（见 wake_rtc.h）。
      // 这里立刻退出：不弹窗、不抢单实例锁、不做任何事。
      return 0;
    }
    // 带值参数：--xxx=VALUE
    const auto take_value = [&](const char* name) -> std::string {
      const std::string prefix = std::string(name) + "=";
      if (arg.size() > prefix.size() && arg.compare(0, prefix.size(), prefix) == 0) {
        return arg.substr(prefix.size());
      }
      return std::string();
    };
    if (arg.rfind("--force-dpi=", 0) == 0) {
      force_dpi = static_cast<unsigned>(std::strtoul(take_value("--force-dpi").c_str(), nullptr, 10));
      continue;
    }
    if (arg.rfind("--simulate-dpi-change=", 0) == 0) {
      simulate_dpi_change = static_cast<unsigned>(
          std::strtoul(take_value("--simulate-dpi-change").c_str(), nullptr, 10));
      continue;
    }
    if (arg.rfind("--paint-stress=", 0) == 0) {
      paint_stress = std::strtol(take_value("--paint-stress").c_str(), nullptr, 10);
      continue;
    }
    if (arg.rfind("--screenshot=", 0) == 0) {
      screenshot_path = take_value("--screenshot");
      continue;
    }
    if (arg.rfind("--screenshot-page=", 0) == 0) {
      screenshot_page = take_value("--screenshot-page");
      continue;
    }
    if (arg.rfind("--screenshot-scroll=", 0) == 0) {
      screenshot_scroll = static_cast<int>(std::strtol(take_value("--screenshot-scroll").c_str(),
                                                       nullptr, 10));
      continue;
    }
    if (arg.rfind("--capture-test=", 0) == 0) {
      capture_test_path = take_value("--capture-test");
      continue;
    }
    if (arg.rfind("--debug-glyphs=", 0) == 0) {
      debug_glyphs_path = take_value("--debug-glyphs");
      continue;
    }
    if (arg == "--debug-snap") {
      debug_snap = true;
      continue;
    }
    if (arg.rfind("--debug-keep-awake=", 0) == 0) {
      debug_keep_awake_sec = static_cast<int>(std::strtol(
          take_value("--debug-keep-awake").c_str(), nullptr, 10));
      continue;
    }
    if (arg.rfind("--debug-kill=", 0) == 0) {
      debug_kill_pid = std::strtoul(take_value("--debug-kill").c_str(), nullptr, 10);
      continue;
    }
    // 裸开关与带值两种写法都要支持：--debug-no-suspend / --debug-no-suspend=30
    if (arg == "--debug-no-suspend") {
      debug_no_suspend = true;
      continue;
    }
    if (arg.rfind("--debug-no-suspend=", 0) == 0) {
      debug_no_suspend = true;
      debug_no_suspend_sec = static_cast<int>(
          std::strtol(take_value("--debug-no-suspend").c_str(), nullptr, 10));
      if (debug_no_suspend_sec < 0) debug_no_suspend_sec = 0;
      continue;
    }
    if (arg.rfind("--debug-idle=", 0) == 0) {
      debug_idle_sec = static_cast<int>(std::strtol(take_value("--debug-idle").c_str(), nullptr, 10));
      if (debug_idle_sec < 0) debug_idle_sec = 0;
      continue;
    }
    if (arg == "--debug-no-lock") {
      debug_no_lock = true;
      continue;
    }
    if (arg == "--debug-overlay") {
      debug_overlay = true;
      continue;
    }
    if (arg.rfind("--debug-tip=", 0) == 0) {
      debug_tip_name = take_value("--debug-tip");
      continue;
    }
    if (arg == "--debug-uia-trace") {
      debug_uia_trace = true;
      continue;
    }
    if (arg == "--debug-resource" || arg.rfind("--debug-resource=", 0) == 0) {
      debug_resource_sec = 5;
      if (arg.size() > 17) {
        debug_resource_sec = static_cast<int>(std::strtol(arg.c_str() + 17, nullptr, 10));
        if (debug_resource_sec < 1) debug_resource_sec = 1;
      }
      continue;
    }
    if (arg.rfind("--debug-thermal=", 0) == 0) {
      debug_thermal_sec = static_cast<int>(std::strtol(take_value("--debug-thermal").c_str(),
                                                       nullptr, 10));
      if (debug_thermal_sec < 0) debug_thermal_sec = 0;
      // 干跑**必须**同时禁用真实挂起：这个开关的目的就是「走完整条链路看它做得对不对」，
      // 而不是真的把机器睡过去。忘了这一条会让验收变成一次意外的休眠。
      if (debug_thermal_sec > 0) {
        debug_no_suspend = true;
        power_remind::set_dry_run(true);
      }
      continue;
    }
    ensure_console();
    std::fprintf(stderr, "未知参数: %s（--help 查看帮助）\n", arg.c_str());
    return 2;
  }

  // --debug-kill=PID：结束进程链路的可脚本化验证入口（误杀不可逆，必须有可重复的证据）。
  // 同样放在设备身份 / 调度线程 / GUI 之前：不建窗、不注册任何东西，跑完即退出。
  if (debug_kill_pid != 0) {
    ensure_console();
#if !defined(DORMOUSE_NO_GUI)
    return gui::debug_kill_probe(debug_kill_pid);
#else
    std::fprintf(stderr, "--debug-kill 需要 GUI 构建\n");
    return 2;
#endif
  }

  // 调试开关：只验证「保持清醒请求确实下发」，因此放在设备身份/调度线程/GUI 之前 ——
  // 不产生设备身份文件、不注册唤醒定时器、不弹窗。
  if (debug_keep_awake_sec > 0) {
    ensure_console();
    // 与生产路径同一条调用（power::set_keep_awake）；生产路径固定由调度线程调用，
    // 这里由主线程调用，两者都是「同一线程开、同一线程关」。
    if (!power::set_keep_awake(true)) {
      std::fprintf(stderr, "SetThreadExecutionState 失败（GetLastError=%lu）\n",
                   static_cast<unsigned long>(GetLastError()));
      return 1;
    }
    std::printf("已下发保持清醒请求（ES_SYSTEM_REQUIRED），%d 秒后清除；\n"
                "期间可在另一个终端执行 `powercfg /requests`，SYSTEM 段应出现本进程。\n",
                debug_keep_awake_sec);
    for (int i = 0; i < debug_keep_awake_sec; ++i) {
      Sleep(1000);
    }
    power::set_keep_awake(false);
    std::printf("已清除保持清醒请求。\n");
    return 0;
  }

  // 干跑开关：置上进程级「禁止真的挂起」标志。UI 线程的 execute_power_action 与调度线程的
  // 到点执行都会读它，因此两条电源路径都被拦住 —— 调试浮层时不必反复重启机器。
  if (debug_no_suspend) {
    power_remind::set_dry_run(true);
  }

  // 调试开关会往 stderr 打日志；GUI 子系统默认没有控制台，这里挂一个便于查看。
  if (force_dpi || !screenshot_path.empty() || paint_stress > 0 || simulate_dpi_change ||
      !capture_test_path.empty() || debug_no_suspend || !debug_glyphs_path.empty() ||
      debug_snap) {
    ensure_console();
  }

#if !defined(DORMOUSE_NO_GUI)
  // 单实例（3.23.3）。
  //
  // 为什么必须有：本程序装的是**全局**低级钩子 + 全局热键，两个实例会各自装钩、各自吞键、
  // 各自弹全屏覆盖层 —— 表现正是「热键时灵时不灵」「关掉一个就正常了」，而用户完全看不出
  // 有两个进程（都缩在托盘）。开机自启里留着一个旧副本时尤其容易踩：旧版本有旧版本的 bug，
  // 新编译的这份反而被抢掉半条输入链。这里直接拦住，并把「谁在跑」告诉用户。
  //
  // 离屏渲染 / 调试模式全部放行：它们是短命进程，且不与正在运行的实例争钩子。
  //
  // 位置必须在调度线程之前：--updated 要等旧进程退出（最多 15 秒），这段时间里本进程
  // 不该开始 tick 计划，否则新旧两个实例会同时执行到点的休眠/唤醒计划。
  const bool headless = !screenshot_path.empty() || !screenshot_page.empty() || paint_stress > 0 ||
                        !capture_test_path.empty() || !debug_glyphs_path.empty() || debug_snap ||
                        force_dpi || simulate_dpi_change > 0 || debug_no_suspend_sec > 0 ||
                        debug_thermal_sec > 0;
  if (!headless && !acquire_single_instance(updated)) return 0;
#endif

  scheduler::SchedulerApp app("", "");

  // 调度线程（唯一常驻工作线程，500ms 一拍）。
  //
  // 改为可停止 + 退出前 join：原先 detach() 之后再用 std::exit() 收尾，本线程会在 CRT
  // 静态析构期间继续 tick() / sleep_for()，属未定义行为（退出码同样可能变成 0xC0000005）。
  // sleep 切成 5×100ms 分段，保证停止信号 100ms 内被响应。
  std::jthread scheduler_thread([&app](std::stop_token stop_token) {
    while (!stop_token.stop_requested()) {
      app.tick();
      for (int i = 0; i < 5 && !stop_token.stop_requested(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
      }
    }
  });
  const auto stop_scheduler = [&]() {
    scheduler_thread.request_stop();
    scheduler_thread.join();
  };

#if !defined(DORMOUSE_NO_GUI)
  gui::GuiContext ctx;
  ctx.app = &app;
  ctx.start_hidden = start_tray;  // --tray：启动即隐藏到托盘
  ctx.updated = updated;
  ctx.force_dpi = force_dpi;
  ctx.screenshot_path = screenshot_path;
  ctx.screenshot_page = screenshot_page;
  ctx.capture_test_path = capture_test_path;
  ctx.debug_glyphs_path = debug_glyphs_path;
  ctx.debug_snap = debug_snap;
  ctx.screenshot_scroll = screenshot_scroll;
  ctx.simulate_dpi_change = simulate_dpi_change;
  ctx.paint_stress = paint_stress;
  ctx.debug_no_suspend_sec = debug_no_suspend_sec;
  ctx.debug_idle_sec = debug_idle_sec;
  ctx.debug_no_lock = debug_no_lock;
  ctx.debug_thermal_sec = debug_thermal_sec;
  ctx.debug_overlay = debug_overlay;
  ctx.debug_tip_name = debug_tip_name;
  ctx.debug_uia_trace = debug_uia_trace;
  // 干跑倒计时的目的是验证「主窗口没被看着时弹置顶浮层」这条路径，所以隐含按托盘模式启动
  // （窗口不显示 → 判定必然走浮层分支）。
  if (debug_no_suspend_sec > 0) ctx.start_hidden = true;
  auto resource_sampler = resource_diagnostics::start(debug_resource_sec);
  const int rc = gui::run(ctx);
  stop_scheduler();
  return rc;  // 正常返回，由 CRT 收尾；不要 std::exit()，跳过栈上对象析构会留下隐患
#else
  stop_scheduler();
  (void)start_tray;
  ensure_console();
  std::fprintf(stderr, "此构建未包含图形界面。\n");
  return 1;
#endif
}

// ---- 入口点分发 ----
// 发布构建（DORMOUSE_GUI_SUBSYSTEM=ON，CMake 默认）：Windows GUI 子系统，
// 双击启动不分配控制台。CRT 不提供 argv，用 GetCommandLineW + CommandLineToArgvW
// 自行取宽参并转 UTF-8 后交给 run_cli。文本输出路径（--help/--version/
// 参数错误）仍由 ensure_console() 按需挂载控制台，故不会闪黑框。
// 关闭 GUI 子系统（OFF，调试测试）则走普通 int main，控制台照常。
#if defined(_WIN32) && defined(DORMOUSE_GUI_SUBSYSTEM)
int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR, int) {
  int argc = 0;
  wchar_t** wargv = CommandLineToArgvW(GetCommandLineW(), &argc);
  std::vector<std::string> argv_storage;
  std::vector<char*> argv;
  if (wargv != nullptr) {
    argv_storage.reserve(static_cast<size_t>(argc));
    argv.reserve(static_cast<size_t>(argc) + 1);
    for (int i = 0; i < argc; ++i) {
      argv_storage.emplace_back(wide_to_utf8(wargv[i]));
      argv.push_back(argv_storage.back().data());
    }
    LocalFree(wargv);
  }
  argv.push_back(nullptr);
  return run_cli(static_cast<int>(argv_storage.size()), argv.data());
}
#else
int main(int argc, char** argv) {
  return run_cli(argc, argv);
}
#endif

