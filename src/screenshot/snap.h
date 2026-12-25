// 光标下的窗口 / 控件 / UI 元素识别（3.23.0）。
//
// 三档粒度（与 sniplite 的 detect=controls|windows|elements 同语义）：
//   Windows  —— 只给顶层窗口；
//   Controls —— 顶层窗口 + ChildWindowFromPointEx 逐层子窗口（默认档）；
//   Elements —— 在 Controls 之上再接 UI Automation（浏览器/Electron 里那种「一块内容」
//               的边界只有 UIA 知道）。
//
// 线程模型（**这一点决定实现形态**）：
//   · Windows / Controls 两档只调 Win32，单次 1~3ms，直接在覆盖层的鼠标处理里同步算；
//   · UIA 档可能阻塞几十到几百毫秒（跨进程调用 + 目标应用卡住），**绝不能进鼠标处理** ——
//     那会让覆盖层拖框掉帧，用户以为程序卡死。因此 UIA 走 Daemon 里的独立线程，
//     算完 PostMessage 回报，覆盖层拿「上一次的结果」显示（滞后一帧可接受）。
//
// 全部坐标是**虚屏物理像素**（与 capture / screenshot_math 同一坐标系）。
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>

#include <stop_token>
#include <string>
#include <vector>

namespace screenshot::snap {

// 识别粒度。取值与配置串的映射见 level_from_key / level_key。
enum class Level { Windows = 0, Controls = 1, Elements = 2 };

inline constexpr int kLevelCount = 3;

inline const char* level_key(Level l) {
  switch (l) {
    case Level::Windows:
      return "windows";
    case Level::Elements:
      return "elements";
    case Level::Controls:
    default:
      return "controls";
  }
}

inline Level level_from_key(const std::string& key) {
  if (key == "windows") return Level::Windows;
  if (key == "elements") return Level::Elements;
  return Level::Controls;
}

inline int level_index(Level l) {
  switch (l) {
    case Level::Windows:
      return 0;
    case Level::Elements:
      return 2;
    case Level::Controls:
    default:
      return 1;
  }
}

inline Level level_at(int index) {
  switch (index) {
    case 0:
      return Level::Windows;
    case 2:
      return Level::Elements;
    default:
      return Level::Controls;
  }
}

inline const char* level_label(Level l) {
  switch (l) {
    case Level::Windows:
      return "整窗";
    case Level::Elements:
      return "元素（UIA）";
    case Level::Controls:
    default:
      return "控件";
  }
}

// 一个候选目标（虚屏坐标）。chain_at 返回**从大到小**排列，覆盖层滚轮切换下标。
struct Candidate {
  RECT rc{};
  std::wstring title;   // 窗口标题 / 元素名字（工具栏提示用）
  std::wstring cls;     // 窗口类名（诊断用）
  bool from_uia = false;
};

// 同步识别。Level::Elements 会调 UIA（可能阻塞几十毫秒），只应由 Daemon 的线程调用；
// 覆盖层自己在鼠标处理里只用 Windows / Controls 两档（1~3ms）。
// exclude 是覆盖层自己的窗口句柄 —— 必须排除，否则光标永远命中覆盖层自己，
// 表现成「窗口识别永远只选中整个屏幕」。
// budget_ms 为 0 表示不限。返回结果按面积**从大到小**排列（索引 0 = 整个窗口）。
std::vector<Candidate> chain_at(POINT pt, Level level, int budget_ms, HWND exclude);

// UIA 档的后台识别线程。start/stop 幂等；stop 会 request_stop 并 join（与 hotkey_host /
// display_host 同款清理顺序，必须早于 GdiplusShutdown —— 它不碰 GDI+，但线程活过窗口
// 销毁会往已释放的 HWND 投消息）。
class Daemon {
 public:
  Daemon() = default;
  ~Daemon();
  Daemon(const Daemon&) = delete;
  Daemon& operator=(const Daemon&) = delete;

  void start(HWND notify, UINT msg_ready);
  void stop();
  bool running() const;

  // 请求一次识别（UI 线程调用，立即返回）。同一时间只保留最新一次请求：
  // 鼠标移动产生几十次请求时，中间那些毫无价值，丢弃比排队好。
  void request(POINT pt, Level level, HWND exclude);

  // 取走最近一次结果（有结果才返回 true，并清空「有新结果」标记）。
  bool take(std::vector<Candidate>& out);

 private:
  void run(std::stop_token stop_token);

  struct Impl;
  Impl* impl_ = nullptr;
};

}  // namespace screenshot::snap
