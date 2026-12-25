// 托盘实现：独立线程 + 消息窗 + Shell_NotifyIconW + 从嵌入资源加载图标。
//
// 图标来源单一化：以前这里现场 GDI 画一个 32×32 实心蓝色方块 + 白色电源符号，
// 跟资源管理器（默认）、Rust 版（圆形带 alpha）、窗口（IDI_APPLICATION）
// 四套各画各的。现在统一从 src/app.rc 嵌入的 IDI_APP_ICON 资源里按
// 当前 DPI 取尺寸，3 个消费点（exe 资源、窗口、托盘）拿到的是同一张图。
#include "gui/tray.h"

#include <atomic>
#include <cstdio>  // snprintf（now_timestamp）
#include <cstring>
#include <memory>
#include <mutex>
#include <queue>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <windows.h>
#include <shellapi.h>

#include "config_store.h"  // data_file_path（tray.log 落盘位置）
#include "gui/app_icon.h"
#include "gui/dpi.h"
#include "gui/process_integrity.h"

namespace gui {
namespace tray {

namespace {

constexpr UINT WM_TRAY_ICON = WM_APP + 1;
constexpr UINT WM_TRAY_NOTIFY = WM_APP + 3;    // 队列气泡
constexpr UINT WM_TRAY_TOOLTIP = WM_APP + 4;   // 更新 tooltip
constexpr UINT WM_TRAY_DPI = WM_APP + 5;       // 主窗口转发的 DPI 变化（wParam = 新 DPI）

// 托盘图标渲染所用 DPI（主窗口 DPI 变化时经 WM_TRAY_DPI 推送更新）。
// 托盘是 HWND_MESSAGE 消息窗，收不到系统 WM_DPICHANGED，必须自己维护。
int g_tray_dpi = 96;

// 菜单命令 ID
enum {
  CMD_SHOW = 1,
  CMD_QUICK_30 = 2,
  CMD_QUICK_60 = 3,
  CMD_NOW_HIB = 4,
  CMD_NOW_SLEEP = 5,
  CMD_GOTO_WAKE = 6,
  CMD_GOTO_SETTINGS = 7,
  CMD_QUIT = 8,
  CMD_CHECK_UPDATE = 9,
};

struct TrayState {
  HWND wnd = nullptr;
  NOTIFYICONDATAW nid = {};
  HICON icon = nullptr;
  std::atomic<bool> running{false};
  // 图标已由托盘线程注册成功（NIM_ADD 返回真）。start() 靠它判断托盘是否可用，
  // 调用方据此决定 --tray 启动时能否真的把主窗口藏起来。
  std::atomic<bool> ready{false};
  Callbacks cbs;
  std::mutex queue_mutex;
  // 待投递的气泡（标题 / 正文 / dwInfoFlags 已按 NotifyLevel 折算好）。
  // 在 UI 线程侧就折算成 flags，托盘线程只负责原样塞进 NOTIFYICONDATAW —— 免得
  // 「等级 → NIIF_*」的映射散在两侧、加一档时漏改一处。
  struct NotifyItem {
    std::wstring title;
    std::wstring text;
    DWORD flags = NIIF_NONE;
  };
  std::queue<NotifyItem> notify_queue;
  // explorer.exe 重启后会广播这个注册消息（广播内容是 explorer 重启了，不是「你该重建」，
  // 所以**无论当前有没有图标都要重新 NIM_ADD**）。0 = 尚未注册。
  // 没有它，资源管理器一重启图标就永久消失，只能重启本程序 —— 这是「托盘没有图标」
  // 最常见的原因。tray_thread_main 用 RegisterWindowMessageW 填上。
  UINT taskbar_created = 0;
  // 注册失败原因。与 notify_queue 共用 queue_mutex（都是低频、只在 UI↔托盘线程间传一次），
  // 不为此新增锁对象 —— 锁越多越容易忘了哪把配哪把。
  std::string last_error;

  // 声明在全部共享状态之后：静态析构时 jthread 先于它访问的状态销毁。
  std::jthread thread;
};

TrayState g_state;

// 死代码：旧版"画一个纯色方块"的实现早已不用（实际托盘用的是下面
// create_power_icon + 现场画电源符号），三个调用点都被替换为从资源加载。
// 完整删除，避免后来人误改。
//
// // 生成 32×32 图标：#0078D4 圆盘 + 白色电源符号。
// HICON create_icon() { ... }
//
// // 在图标上画电源符号（直接在 DC 上画线，用 GDI 简单线条）。
// // sz 为实际像素尺寸（按 DPI 放大，4K 下不再糊）；基准坐标空间为 32，
// // 所有几何按 f = sz/32 缩放，线宽同步缩放。
// HICON create_power_icon(int sz) { ... }

// 按当前 DPI 重建托盘图标并 NIM_MODIFY（不释放 nid 其余字段）。
//
// 只服务于 DPI 变化这一条路径（explorer 重启的恢复走 add_tray_icon）。两条路径刻意不合并：
// DPI 变化时 nid 的其余字段（hWnd / uCallbackMessage / guidItem）全都还有效，重建只会平白
// 多一次 GUID / uVersion 的协商；而 explorer 重启后 shell 侧的注册已经不存在了，
// 必须重新 NIM_ADD 才能恢复。
void rebuild_icon() {
  const int sz = app_icon::best_loaded_size(app_icon::tray_size_for_dpi(g_tray_dpi));
  HICON new_icon = app_icon::load(sz);
  if (!new_icon) return;
  if (g_state.icon) DestroyIcon(g_state.icon);
  g_state.icon = new_icon;
  g_state.nid.hIcon = new_icon;
  g_state.nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
  Shell_NotifyIconW(NIM_MODIFY, &g_state.nid);
}

// 3.16.0 曾在这里定义过一个固定图标 GUID 并升到 NOTIFYICON_VERSION_4，现已移除。
// 当时以为它是「托盘注册 100% 失败」的根因，**实测证明不是**（真因是进程运行在 Low
// 完整性级别，见 process_integrity.h）。v4 的风险说明在 add_tray_icon() 里，
// 结论不变：标识必须交给 (hWnd, uID)，别用固定 GUID。

// NIM_ADD 失败时的提示文案。
//
// **有真因就先说真因**：进程完整性级别低于 Medium 时，UIPI 不允许它给任务栏
// （explorer，Medium IL）发消息，`Shell_NotifyIcon` 必然返回 FALSE 且
// `GetLastError()` = ERROR_ACCESS_DENIED(5)。这条是**确定性**的，不再重试也无意义，
// 文案必须直接给出修法（见 process_integrity.h 顶部的完整解释）。
//
// ⚠ 关于「GetLastError 不可信」这条历史结论（3.16.0 曾据此把 5 判成「上一次调用的
// 残留值」，从而把排查方向带偏）：**它是错的，已被实测推翻**。调用前 `SetLastError(0)`
// 清零后，失败时读到的 5 就是本次 `Shell_NotifyIcon` 自己设的 ERROR_ACCESS_DENIED ——
// 真因正是「进程 Low IL 被 UIPI 拦住」。之所以当初误判，是因为没有清零、也没有去查
// 调用方自己的完整性级别（当时看到的是 switch 分支里残留的旧值）。
// 结论：**失败路径里 GetLastError 可用，但必须先 SetLastError(0)**（下面的重试循环就是
// 这么做的），且不要把某个错误码当成全部可能原因 —— 无法定案时保留「可能」措辞。
//
// **诊断信息刻意放进 toast，而不是只写日志**：日志文件可能静默写失败
// （低完整性进程尤其如此，见 append_tray_log），而 toast 是唯一被证明一定能到达
// 用户的通道。文案长度受 toast 限制（单行、超宽时左端被推出窗口），
// 所以只留能定案的几项，且都写短。
std::string tray_add_failed_reason(bool icon_ok, int attempts, int px, DWORD err_hint,
                                   process_integrity::Level il) {
  if (err_hint == ERROR_ACCESS_DENIED && process_integrity::blocks_shell_messaging(il)) {
    return process_integrity::low_integrity_advice();
  }
  std::string s = "托盘注册失败：图标资源 ";
  s += icon_ok ? "已加载" : "缺失";
  s += " · 重试 " + std::to_string(attempts) + " 次 · " + std::to_string(px) + "px";
  s += " · 错误码 " + std::to_string(err_hint);
  s += " · 完整性 " + std::string(process_integrity::level_name(il));
  return s;
}

// 本地时间戳（yyyy-MM-dd HH:mm:ss）。日志与用户排查都要看时间，格式必须固定。
std::string now_timestamp() {
  SYSTEMTIME st = {};
  GetLocalTime(&st);
  char buf[32] = {};
  std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d", st.wYear, st.wMonth,
                st.wDay, st.wHour, st.wMinute, st.wSecond);
  return std::string(buf);
}

// 追加一行诊断日志到 <app_data_dir>\tray.log。
//
// 只作**补充**记录（关键诊断已经放进 toast 了），所以写失败不再是问题——但这里必须
// **同时**留两个去处，否则「日志没生成」这件事本身会变成黑洞：
//   ① 主通道 <app_data_dir>\tray.log（用户排查时最容易找到，与 config.toml 同目录）；
//   ② 后备通道 **exe 同目录**的 tray.log —— 低完整性进程（见 process_integrity.h）
//      写 %APPDATA% 会被文件系统的强制标签策略拒绝，而托盘失败恰恰**只**在这种进程里
//      发生。实测：那种情况下 ① 一行都没写出来，② 正常。
//   ③ 两处都失败时用 OutputDebugStringW 留痕（DebugView / VS 输出窗口可见）。
void append_tray_log(const std::string& line) {
  const std::string text = "[" + now_timestamp() + "] " + line + "\n";
  const auto write_to = [&text](const std::wstring& path) -> bool {
    HANDLE h = CreateFileW(path.c_str(), FILE_APPEND_DATA,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    WriteFile(h, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
    CloseHandle(h);
    return true;
  };

  bool ok = write_to(config_store::data_file_path(L"tray.log"));
  if (wchar_t exe[MAX_PATH] = {}; GetModuleFileNameW(nullptr, exe, MAX_PATH) > 0) {
    std::wstring dir(exe);
    if (const size_t slash = dir.find_last_of(L'\\'); slash != std::wstring::npos) {
      dir.resize(slash + 1);
      ok = write_to(dir + L"tray.log") || ok;
    }
  }
  if (!ok) {
    const DWORD err = GetLastError();
    OutputDebugStringW((L"[tray] log open failed, err=" + std::to_wstring(err) + L"\n").c_str());
  }
}

// 设置 nid 全部字段并注册图标（首次注册与 explorer 重启恢复的**唯一入口**）。
//
// 抽出来是因为两处各写一遍必然漂移：漏改一处 uVersion 或 guidItem，表现就是
// 「首次能显示、重启 explorer 后消失」或反过来 —— 极难复现。
//
// 带重试：NIM_ADD 最常见的失败原因是**通知区域尚未就绪** —— 开机自启时本进程可能
// 跑在 explorer 之前，此时 shell 会拒绝注册，而几秒后 explorer 起来就好了。
// 这类瞬时故障重试即可覆盖，纯失败一次就永久放弃会把「稍后就好」变成「永远没有」。
// 重试间隔递增且总时长受限（约 1.6s），因为 start() 只等 1.5s，不能拖太久。
bool add_tray_icon() {
  g_state.nid = {};
  g_state.nid.cbSize = sizeof(g_state.nid);
  g_state.nid.hWnd = g_state.wnd;
  g_state.nid.uID = 1;
  g_state.nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
  g_state.nid.uCallbackMessage = WM_TRAY_ICON;
  g_state.nid.hIcon = g_state.icon;
  g_state.nid.guidItem = GUID{};  // 见下方注释：刻意留空（v1 标识）
  lstrcpynW(g_state.nid.szTip, L"睡鼠管家", 128);

  // ── 注册（带重试）──
  // GetLastError 每次调用前都清零：否则读到的是**上一次 API 调用**留下的值（正是这一点
  // 让 3.16.0 把 ERROR_ACCESS_DENIED 误判成「残留值、不可信」，见 tray_add_failed_reason
  // 的注释）。清零后这个数字就是本次调用的真实结果。
  //
  // 完整性级别先查一次：它决定「重试有没有意义」——低完整性被 UIPI 拦住是确定性的，
  // 再试 3 次只会让 start() 在 UI 线程上白等 1.5s，还把一个假象（「等一会儿就好」）
  // 写进用户看到的文案里。
  const process_integrity::Level integrity = process_integrity::current_process_level();
  const bool uipi_blocked = process_integrity::blocks_shell_messaging(integrity);
  bool added = false;
  DWORD last_err = 0;
  int attempts = 0;
  constexpr int kMaxAttempts = 4;
  constexpr DWORD kRetryDelayMs = 250;
  for (int i = 0; i < kMaxAttempts; ++i) {
    attempts = i + 1;
    SetLastError(0);
    if (Shell_NotifyIconW(NIM_ADD, &g_state.nid)) {
      added = true;
      break;
    }
    last_err = GetLastError();
    if (last_err == ERROR_ACCESS_DENIED && uipi_blocked) {
      break;  // 确定性失败：重试不可能成功（真因见 process_integrity.h）
    }
    if (i + 1 < kMaxAttempts) {
      Sleep(kRetryDelayMs * static_cast<DWORD>(i + 1));  // 100% / 200% / 300% 递增
    }
  }
  if (!added) {
    // 失败时把**可复核的事实**写进日志；关键诊断则直接进 toast（见 tray_add_failed_reason）。
    const int px = app_icon::tray_size_for_dpi(g_tray_dpi);
    const bool icon_ok = g_state.icon != nullptr;
    append_tray_log("NIM_ADD failed after " + std::to_string(attempts) + " attempts" +
                    " last_error=" + std::to_string(last_err) +
                    " process_integrity=" + process_integrity::level_name(integrity) +
                    " uipi_blocked=" + (uipi_blocked ? "1" : "0") +
                    " hwnd=" + std::to_string(reinterpret_cast<uintptr_t>(g_state.wnd)) +
                    " icon=" + std::to_string(reinterpret_cast<uintptr_t>(g_state.icon)) +
                    " icon_null=" + (icon_ok ? "0" : "1") + " requested_px=" +
                    std::to_string(px) + " dpi=" + std::to_string(g_tray_dpi));
    if (last_err == ERROR_ACCESS_DENIED && uipi_blocked) {
      // 真因只在这一种组合下成立（见 process_integrity.h）；完整修法只进日志，
      // toast 那边只放短句。
      append_tray_log(process_integrity::low_integrity_log_detail());
    }
    std::lock_guard<std::mutex> lock(g_state.queue_mutex);
    g_state.last_error = tray_add_failed_reason(icon_ok, attempts, px, last_err, integrity);
    // ready 必须由本函数统一发布：否则 explorer 重启后重注册失败时，ready 仍停留在
    // 上次的 true，调用方会拿到「托盘可用」这个与事实相反的答案。
    g_state.ready.store(false);
    return false;
  }
  // 刻意**不设** guidItem / NOTIFYICON_VERSION_4。3.16.0 曾经设过一个固定 GUID 并升到
  // v4，当时把「托盘注册 100% 失败」记在了它头上并回退 —— **后来的实测证明回退并没有
  // 修好问题，真因是进程跑在 Low 完整性级别被 UIPI 拦住**（见 process_integrity.h；
  // 同一个 exe 换个不被标记为 Low 的目录就能注册成功）。也就是说下面这些理由是
  // 「v4 本身的风险」，不是那次故障的成因，别再拿它当解释：
  //
  //   v4 用 guidItem 而不是 (hWnd, uID) 标识一个图标。固定 GUID 听起来更稳，实际两个
  //   真实风险：
  //     ① **进程被强杀时不会执行 NIM_DELETE**，shell 里留下该 GUID 的僵尸注册。据观察
  //        同一 GUID 只允许一个注册，之后 NIM_ADD 会一直失败到 explorer 重启；
  //        **打包流程会强杀运行中的实例来释放文件锁**，正好是制造僵尸的典型场景。
  //     ② 每次启动用随机 GUID 更糟：explorer 重启后按旧 GUID 找不到也建不出，正好把
  //        WM_TASKBARCREATED 恢复路径的意义一并废掉。
  //
  //   v1 标识是 (hWnd, uID)，hWnd 随进程消亡，进程一死标识即失效，**不会阻塞下一次启动**。
  //   v1 的代价只是 NIN_BALLOONUSERCLICK 偶发不可靠（点升级气泡不弹主窗口），
  //   换一个能用的托盘，这笔买卖非常划算。
  //   将来若要上 v4，必须先解决「如何回收自己上一进程残留的 GUID 注册」，而不是随手
  //   写个常量。
  {
    std::lock_guard<std::mutex> lock(g_state.queue_mutex);
    g_state.last_error.clear();
  }
  // 放行 start() 的等待循环：图标此刻真的在托盘里了。
  g_state.ready.store(true);
  return true;
}

// 构造托盘菜单（右键面板的「更多 ⋯」与历史右键菜单共用同一份定义）。
HMENU build_menu() {
  HMENU menu = CreatePopupMenu();
  if (!menu) return nullptr;
  AppendMenuW(menu, MF_STRING, CMD_SHOW, L"打开电源计划");
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(menu, MF_STRING, CMD_QUICK_30, L"30 分钟后休眠");
  AppendMenuW(menu, MF_STRING, CMD_QUICK_60, L"1 小时后休眠");
  AppendMenuW(menu, MF_STRING, CMD_NOW_HIB, L"立即休眠（10 秒倒计时）");
  AppendMenuW(menu, MF_STRING, CMD_NOW_SLEEP, L"立即睡眠（10 秒倒计时）");
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(menu, MF_STRING, CMD_GOTO_WAKE, L"唤醒定时器");
  AppendMenuW(menu, MF_STRING, CMD_GOTO_SETTINGS, L"设置");
  AppendMenuW(menu, MF_STRING, CMD_CHECK_UPDATE, L"检查更新");
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(menu, MF_STRING, CMD_QUIT, L"退出");
  return menu;
}

LRESULT CALLBACK tray_wndproc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
  // explorer.exe 重启后会给所有顶层窗口广播 TaskbarCreated，意思是「托盘被重置了」。
  // 必须重新 NIM_ADD，否则图标永久消失（开机自启的竞态、资源管理器崩溃、用户手动重启
  // 都会走到这里）—— 这是「启动后托盘没有图标」最常见的原因。
  //
  // 不能写成 `case WM_TASKBARCREATED` 参与下面的 switch：它是 RegisterWindowMessage
  // 动态分配的值，必须在运行时比较，因此单独用 if 提前返回。
  if (g_state.taskbar_created != 0 && msg == g_state.taskbar_created) {
    // 图标句柄可能已被 shell 释放（explorer 重启），重新按当前 DPI 载一次最稳。
    const int sz = app_icon::best_loaded_size(app_icon::tray_size_for_dpi(g_tray_dpi));
    HICON icon = app_icon::load(sz);
    if (icon) {
      if (g_state.icon) DestroyIcon(g_state.icon);
      g_state.icon = icon;
    }
    // 恢复失败不弹提示：此刻正在启动过程中，弹窗没人看得见，而且这属于系统侧故障。
    // 图标确实进不来时用户仍可用主窗口操作。
    add_tray_icon();
    return 0;
  }
  switch (msg) {
    case WM_TRAY_ICON:
      if (LOWORD(lParam) == WM_LBUTTONUP) {
        if (g_state.cbs.toggle_window) g_state.cbs.toggle_window();
      } else if (LOWORD(lParam) == NIN_BALLOONUSERCLICK) {
        // 点气泡本身：把主窗口叫到前台。升级提示气泡点下去没反应会显得像卡住了。
        if (g_state.cbs.show_window) g_state.cbs.show_window();
      } else if (LOWORD(lParam) == WM_RBUTTONUP || LOWORD(lParam) == WM_CONTEXTMENU) {
        // 右键不再直接弹原生菜单，而是让 UI 线程在光标处弹出「快捷控制面板」
        // （面板底部的「更多 ⋯」再回这份菜单）。这里只投递回调 —— 这是托盘线程，
        // 窗口/GDI+/UiState 一律归 UI 线程所有，不能就地建窗或改状态。
        if (g_state.cbs.quick_panel) g_state.cbs.quick_panel();
      }
      return 0;
    case WM_TRAY_NOTIFY: {
      // 处理气泡队列（一条一条来）
      TrayState::NotifyItem item;
      {
        std::lock_guard<std::mutex> lock(g_state.queue_mutex);
        if (g_state.notify_queue.empty()) return 0;
        item = g_state.notify_queue.front();
        g_state.notify_queue.pop();
      }
      g_state.nid.uFlags = NIF_INFO;
      lstrcpynW(g_state.nid.szInfoTitle, item.title.c_str(), 64);
      lstrcpynW(g_state.nid.szInfo, item.text.c_str(), 256);
      g_state.nid.dwInfoFlags = item.flags;
      g_state.nid.uTimeout = 8000;
      Shell_NotifyIconW(NIM_MODIFY, &g_state.nid);
      // 队列还有 -> 继续投递
      {
        std::lock_guard<std::mutex> lock(g_state.queue_mutex);
        if (!g_state.notify_queue.empty()) {
          SetTimer(hwnd, 1, 500, nullptr);
        }
      }
      return 0;
    }
    case WM_TRAY_TOOLTIP: {
      // wParam=1 时 lParam 是 new[] 的 wchar_t*，负责释放
      std::unique_ptr<wchar_t[]> owned(reinterpret_cast<wchar_t*>(lParam));
      std::wstring tip = owned ? std::wstring(owned.get()) : std::wstring(L"dormouse");
      g_state.nid.uFlags = NIF_TIP;
      lstrcpynW(g_state.nid.szTip, tip.c_str(), 128);
      Shell_NotifyIconW(NIM_MODIFY, &g_state.nid);
      return 0;
    }
    case WM_TRAY_DPI: {
      // 主窗口转发的 DPI 变化（HWND_MESSAGE 收不到 WM_DPICHANGED）。刷新渲染 DPI
      // 并重建图标，4K 下保持清晰。
      g_tray_dpi = static_cast<int>(wParam);
      rebuild_icon();
      return 0;
    }
    case WM_TIMER:
      KillTimer(hwnd, 1);
      PostMessageW(hwnd, WM_TRAY_NOTIFY, 0, 0);
      return 0;
    case WM_DESTROY:
      Shell_NotifyIconW(NIM_DELETE, &g_state.nid);
      PostQuitMessage(0);
      return 0;
  }
  return DefWindowProcW(hwnd, msg, wParam, lParam);
}

std::wstring to_w(const std::string& s) {
  if (s.empty()) return std::wstring();
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
  std::wstring w(n, 0);
  MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), &w[0], n);
  return w;
}

void tray_thread_main(std::stop_token stop_token) {
  WNDCLASSW wc = {};
  wc.lpfnWndProc = tray_wndproc;
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.lpszClassName = L"dormouse_tray";
  RegisterClassW(&wc);

  // explorer 重启的恢复信号。必须在建窗**之前**注册：建窗之后、消息循环跑起来之前这段时间
  // 若恰好发生 explorer 重启，消息会丢（没人处理），图标就永久没了。
  g_state.taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");

  g_state.wnd = CreateWindowExW(0, wc.lpszClassName, L"tray", 0, 0, 0, 0, 0,
                                HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
  if (!g_state.wnd) {
    // 记下原因：否则「托盘没图标」在窗口模式下依然完全无从排查。
    const DWORD err = GetLastError();
    append_tray_log("CreateWindowExW failed last_error_hint=" + std::to_string(err) +
                    " (hWnd is the tray callback target, must be valid)");
    {
      std::lock_guard<std::mutex> lock(g_state.queue_mutex);
      g_state.last_error = "托盘窗口创建失败（系统未提供原因码，错误码参考值 " +
                           std::to_string(err) + "）";
    }
    g_state.running = false;
    return;
  }

  g_tray_dpi = static_cast<int>(dpi::current());
  const int sz = app_icon::best_loaded_size(
      app_icon::tray_size_for_dpi(g_tray_dpi));
  g_state.icon = app_icon::load(sz);
  if (!g_state.icon) {
    // 资源缺失（构建时未挂 app.rc）：托盘仍可加，但用 IDI_APPLICATION 兜底。
    // 这种情况仅会在开发分支/被改坏时出现，正常 release 走不到。
    g_state.icon = LoadIconW(nullptr, (LPCWSTR)IDI_APPLICATION);
  }
  // 字段设置 + NIM_ADD + NIM_SETVERSION 全部收在 add_tray_icon 里，与 explorer 重启
  // 恢复路径共用同一个入口 —— 两处各写一遍必然漂移（漏改 guidItem 就变成「图标偶尔消失」）。
  if (!add_tray_icon()) {
    // 失败降级：托盘不可用，仍运行（窗口模式）。
    // 必须先把 wnd 置空：否则 notify / update_tooltip / stop 全都会往这个刚被销毁的
    // 窗口 PostMessage，留下一个指向死窗口的悬垂句柄。
    DestroyWindow(g_state.wnd);
    g_state.wnd = nullptr;
    g_state.running = false;
    return;
  }
  // 注意：g_state.ready 已由 add_tray_icon 在NIM_ADD 成功后发布（唯一出口），
  // 这里不要再重复赋值 —— 两处各写一遍的状态迟早会漂，而漂了的表现是
  // 「start() 说托盘可用、界面上却提示没有图标」。

  // stop_token -> 托盘消息循环的 WM_CLOSE。stop() 的 request_stop() 同步触发这里；
  // 若请求早在回调注册前就已发出，stop_callback 构造时也会立刻执行同一条投递。
  const HWND tray_wnd = g_state.wnd;
  std::stop_callback close_on_stop(stop_token, [tray_wnd] {
    if (tray_wnd != nullptr) PostMessageW(tray_wnd, WM_CLOSE, 0, 0);
  });

  MSG msg;
  while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }

  if (g_state.icon) {
    DestroyIcon(g_state.icon);
    g_state.icon = nullptr;
  }
  g_state.wnd = nullptr;
  g_state.ready = false;
  g_state.running = false;
}

}  // namespace

void popup_menu(HWND owner, POINT pt) {
  HMENU menu = build_menu();
  if (!menu) return;
  // SetForegroundWindow 是 TrackPopupMenu 的前置要求：否则点击菜单外区域时菜单不会消失，
  // 连续点击还可能叠出多个菜单。消息窗（HWND_MESSAGE）永远成不了前台窗口，所以历史实现
  // 这里注定失败、只能靠 PostMessage(WM_NULL) 复位；现在 owner 是真实顶层窗口
  // （快捷面板或主窗口），调用能真正生效。
  SetForegroundWindow(owner);
  // 不用 TPM_RETURNCMD：菜单项以 WM_COMMAND 投递到 owner，由 owner 转交
  // dispatch_menu_command，避免在菜单的内部消息循环里直接执行回调（重入风险）。
  TrackPopupMenu(menu, TPM_RIGHTBUTTON, pt.x, pt.y, 0, owner, nullptr);
  PostMessageW(owner, WM_NULL, 0, 0);
  DestroyMenu(menu);
}

bool dispatch_menu_command(int id) {
  auto& cbs = g_state.cbs;
  switch (id) {
    case CMD_SHOW: if (cbs.show_window) cbs.show_window(); return true;
    case CMD_QUICK_30: if (cbs.quick_hibernate) cbs.quick_hibernate(30); return true;
    case CMD_QUICK_60: if (cbs.quick_hibernate) cbs.quick_hibernate(60); return true;
    case CMD_NOW_HIB: if (cbs.power_action) cbs.power_action("hibernate"); return true;
    case CMD_NOW_SLEEP: if (cbs.power_action) cbs.power_action("sleep"); return true;
    case CMD_GOTO_WAKE: if (cbs.goto_wake) cbs.goto_wake(); return true;
    case CMD_GOTO_SETTINGS: if (cbs.goto_settings) cbs.goto_settings(); return true;
    case CMD_CHECK_UPDATE: if (cbs.check_update) cbs.check_update(); return true;
    case CMD_QUIT: if (cbs.quit) cbs.quit(); return true;
    default: return false;
  }
}

bool start(const Callbacks& cbs) {
  if (g_state.running) return g_state.ready.load();
  g_state.cbs = cbs;
  g_state.ready = false;
  g_state.running = true;
  g_state.thread = std::jthread(tray_thread_main);
  // 等托盘线程把图标注册完（或明确失败）再返回：调用方据此决定 --tray 启动时
  // 能否藏起主窗口——托盘失败又藏窗口，进程就彻底看不见了。
  // 正常路径几十毫秒内就绪；资源管理器无响应时最多等 1.5s 后按失败处理。
  for (int i = 0; i < 30 && !g_state.ready.load() && g_state.running.load(); ++i) {
    Sleep(50);
  }
  return g_state.ready.load();
}

void stop() {
  if (g_state.thread.joinable()) g_state.thread.request_stop();
  if (g_state.wnd) {
    PostMessageW(g_state.wnd, WM_CLOSE, 0, 0);
  }
  // 不能按 running 提前返回：托盘线程注册失败时会自行把 running 置 false 并退出，
  // 此处若直接 return，线程对象仍是 joinable，静态析构时 jthread 会先 request_stop 再 join。
  if (g_state.thread.joinable()) {
    g_state.thread.join();
  }
  g_state.running = false;
}

bool ready() { return g_state.ready.load(); }

std::string last_error() {
  std::lock_guard<std::mutex> lock(g_state.queue_mutex);
  return g_state.last_error;
}

void notify(const std::string& title, const std::string& text, NotifyLevel level) {
  // 托盘不可用（NIM_ADD 失败 / 已 stop）：静默丢弃。窗口内 Toast 由调用方另行推送，
  // 因此这里的降级路径不会让提醒彻底消失。
  if (!g_state.wnd) return;
  TrayState::NotifyItem item;
  item.title = to_w(title);
  item.text = to_w(text);
  item.flags = level == NotifyLevel::Alert ? NIIF_WARNING : NIIF_NONE;
  {
    std::lock_guard<std::mutex> lock(g_state.queue_mutex);
    if (g_state.notify_queue.size() >= 4) {
      g_state.notify_queue.pop();  // 上限 4，丢弃最旧
    }
    g_state.notify_queue.push(std::move(item));
  }
  PostMessageW(g_state.wnd, WM_TRAY_NOTIFY, 0, 0);
}

void update_tooltip(const std::string& text) {
  if (!g_state.wnd) return;
  wchar_t* buf = new wchar_t[129];
  std::wstring w = to_w(text);
  size_t n = w.size() < 128 ? w.size() : 128;
  wmemcpy(buf, w.c_str(), n);
  buf[n] = 0;
  if (!PostMessageW(g_state.wnd, WM_TRAY_TOOLTIP, 1,
                    reinterpret_cast<LPARAM>(buf))) {
    delete[] buf;
  }
}

void notify_dpi_change(unsigned dpi) {
  if (g_state.wnd) PostMessageW(g_state.wnd, WM_TRAY_DPI, dpi, 0);
}

}  // namespace tray
}  // namespace gui
