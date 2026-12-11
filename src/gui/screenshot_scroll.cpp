// 长截图会话实现（见 screenshot_scroll.h 的结构说明）。
#include "gui/screenshot_scroll.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <objbase.h>
#include <windows.h>

#include <gdiplus.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "gui/annot_math.h"
#include "gui/debug_log.h"
#include "gui/overlays.h"
#include "gui/pin_window.h"
#include "gui/runtime.h"
#include "gui/screenshot_naming.h"
#include "gui/screenshot_overlay.h"
#include "gui/theme.h"
#include "gui/widgets.h"
#include "screenshot/annot.h"
#include "screenshot/capture.h"
#include "screenshot/image_io.h"
#include "screenshot/stitch.h"

namespace gui::screenshot_scroll {

namespace {

constexpr UINT kTimerTick = 1;
constexpr int kTickMs = 30;
constexpr int kTickQuietMs = 120;
constexpr int kQuietLimit = 12;
// 快档采样（3.33.6）：丢帧的根因是「一拍内页面走超过一屏」，采样越密越不容易踩中。
// 丢帧或上一拍位移已接近半屏时切 10ms，连续 kFastTicks 拍（≈0.4s）后自然回落。
constexpr int kTickFastMs = 10;
constexpr int kFastTicks = 40;

// 会话热键：**逐条照抄普通截图覆盖层那张表**（screenshot_overlay.cpp 的 on_key_down 与
// shortcut_of_slot），这样用户在两个界面之间不需要换手感：
//   Enter / Ctrl+C = 复制（覆盖层 Enter 与 Ctrl+C 都是 finish_copy）
//   Ctrl+S = 另存为       Ctrl+T / Ctrl+P = 贴图（P 是覆盖层的兼容别名）
//   Esc = 取消（覆盖层 request_cancel）
// 3.33.4 之前只注册了 Enter + Ctrl+S + Ctrl+T：**Ctrl+C 与 Ctrl+P 漏了**，用户按覆盖层的
// 习惯按 Ctrl+C 会什么都不发生 —— 「快捷键与截图一致」这条实际被打破。
// **只许占用「页面上不用于滚动的键」**：PageDown / PageUp / 空格 / 方向键 / Home / End
// 是用户滚页面要用的，一个都不能注册 —— 注册了就轮到我们先吃，页面翻不动。
// Enter / Esc 是硬要求（注册失败即启动失败）；四个 Ctrl 组合是 best-effort
// （被别的软件占用时只记日志，按钮照样能用），否则一个第三方软件的占用就能让长截图起不来。
constexpr UINT_PTR kHotCopy = 0x5000;      // Enter
constexpr UINT_PTR kHotCancel = 0x5001;    // Esc
constexpr UINT_PTR kHotSaveAs = 0x5002;    // Ctrl+S
constexpr UINT_PTR kHotPin = 0x5003;       // Ctrl+T
constexpr UINT_PTR kHotCopyCtrl = 0x5004;  // Ctrl+C
constexpr UINT_PTR kHotPinP = 0x5005;      // Ctrl+P
// 暂停 / 继续（3.34.0）：P 不与页面滚动冲突（Space / PageDown / 方向键都留给页面）。
// best-effort：被占用只记日志，操作条按钮照样能点。
constexpr UINT_PTR kHotPause = 0x5006;     // P

// 操作条：按钮做成**两行**（名称 + 快捷键），否则用户看不到「按哪个键能干这件事」——
// 覆盖层工具栏靠 hover 浮层提示键位，这里没有浮层空间，就把键位常驻印在按钮上。
// 高度因此比覆盖层的 30px 级按钮高一档（46 条 / 36 按钮）。
constexpr int kBarH = 46;      // 操作条高（逻辑像素）
constexpr int kBarW = 600;     // 操作条宽（逻辑像素）
constexpr int kBarBtnH = 36;   // 条上按钮高（两行：名称 + 键位）
constexpr int kViewW = 140;    // 缩略图条宽（逻辑像素）
constexpr int kThumbMaxRows = 4000;  // 缩略图行上限（预览条放得下的量）

const wchar_t* kScrollClass = L"dormouse.screenshot_scroll";

// 操作条按钮命令（语义与覆盖层 finish_copy / finish_save / finish_pin / request_cancel 对齐）。
// 3.34.0 新增 kCmdAnnotate（进长图标注编辑）。
//
// 3.34.1：**暂停不做按钮**，只留 P 键（状态文字会写「已暂停 · 按 P 继续」）。
// 原因是 bar 上「暂停」与「标注」并排，用户会以为必须先按暂停才能标注 —— 而标注本来
// 就不需要暂停（见 do_annotate），多这一格只是在制造一个不存在的先后顺序。
enum BarCmd { kCmdCopy = 1, kCmdSaveAs, kCmdPin, kCmdAnnotate, kCmdClose };

// 会话窗口自有消息：低级鼠标钩子捕获右键后投递到 frame（钩子里不能直接弹确认框）。
constexpr UINT kMsgScrollCancel = WM_APP + 0x62;

struct Session {
  bool on = false;
  RECT sel{};
  int w = 0;
  int h = 0;
  POINT frame_origin{0, 0};  // frame 窗口在虚屏中的原点（绘制偏移用）
  HWND frame = nullptr;
  HWND bar = nullptr;
  HWND view = nullptr;
  HHOOK mouse_hook = nullptr;  // 会话期间的低级鼠标钩子（只为右键取消，见 create_windows）
  screenshot::stitch::State st{};
  std::vector<uint32_t> frame_buf;  // 最近一帧（w*h BGRA）
  std::vector<uint32_t> thumb;      // 缩略图（tw × trows，0x00RRGGBB）
  int tw = 0;
  int trows = 0;
  int tcap = 0;
  int quiet = 0;  // 连续无变化 tick 数
  int fast = 0;   // 快档剩余拍数（丢帧 / 滚太快时拉高采样率，见 tick）
  int tick_ms = kTickMs;  // 当前定时器间隔（避免每拍都 SetTimer）
  // 缩略图条的放大查看（3.33.6）：单击进入/退出，按住上下拖动浏览画布细节。
  bool loupe = false;
  int loupe_row = 0;         // 放大视图首行的画布行号
  int loupe_cache_row = -1;  // loupe_buf 对应的首行（-1 = 需要重建）
  int loupe_cache_rows = -1; // loupe_buf 对应的画布行数
  std::vector<uint32_t> loupe_buf;  // tw × view_h，与 thumb 同格式（0x00RRGGBB）
  int view_drag_y = 0;              // 拖动起点（客户区 y）
  int view_drag_row = 0;            // 拖动起点对应的画布行
  bool view_dragging = false;
  ULONGLONG view_click_ms = 0;      // 上一次单击的时刻（0 = 还没有，双击判定用）
  int view_click_y = 0;
  Options opt{};
  bool busy = false;  // 输出动作进行中（防连按 / 防定时器与对话框并发抓帧）
  // 暂停抓帧（3.34.0）：冻结画面，让用户去页面调试 / 等加载；恢复后靠 stitch 的
  // 全画布重定位接回原位置（3.33.6），不需要用户滚回原处。
  bool paused = false;
  // 长图标注（3.34.0）：标注存**画布行坐标**（画布只向下增长，继续拼接不会让它错位）。
  // 文档由会话持有 —— 编辑器只借指针，返回后撤销栈与标注都还在。
  gui::annot_math::Doc doc;
  std::vector<uint8_t> edit_img;  // 进编辑器时 materialize 的底图（w × rows × 4，BGRA）
  // 操作条 / 预览条几何（绘制与命中共用一份）。
  int bar_w = 0;
  int bar_h = 0;
  int view_w = 0;
  int view_h = 0;
  // 操作条按钮表：**画在哪就能点哪**（与覆盖层 layout_toolbar/hit_toolbar 同一约定）。
  struct BarItem {
    gui::RectF rect;
    int cmd = 0;
  };
  std::vector<BarItem> bar_items;
  int bar_hover = -1;
  int bar_text_right = 0;  // 状态文字可用的右边界（layout_bar 算，绘制用）
  std::vector<screenshot::MonitorTile> tiles;  // begin 时抓一次拿 DPI
};

Session g;

std::string to_utf8(const std::wstring& w) {
  if (w.empty()) return std::string();
  const int n = ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0,
                                     nullptr, nullptr);
  if (n <= 0) return std::string();
  std::string s(static_cast<std::size_t>(n), '\0');
  ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr,
                        nullptr);
  return s;
}

// 选区所在显示器的 DPI scale（与覆盖层同款：MonitorTile 逐块匹配）。
float dpi_scale() {
  const HMONITOR mon = ::MonitorFromRect(&g.sel, MONITOR_DEFAULTTONEAREST);
  if (mon != nullptr) {
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (::GetMonitorInfoW(mon, &mi)) {
      for (const screenshot::MonitorTile& tile : g.tiles) {
        if (tile.rc.left == mi.rcMonitor.left && tile.rc.top == mi.rcMonitor.top) {
          return tile.scale > 0.0f ? tile.scale : 1.0f;
        }
      }
    }
  }
  return 1.0f;
}

int scaled(int v) { return static_cast<int>(std::lround(v * dpi_scale())); }

// 只有**与选区重叠**的会话窗口才需要把自己排除出抓屏（3.33.7）。
//
// 抓帧只 BitBlt 选区，落在选区外的窗口本来就入不了镜；而 WDA_EXCLUDEFROMCAPTURE 有个
// 副作用：窗口在**靠抓屏的显示链**上都不可见 —— 远程桌面 / 投屏 / 第三方远控 / 系统放大镜
// 全是这条路。对这类用户，「长截图的 UI 不见了」指的就是它们被整体滤掉了（截图本身照常）。
// 所以只在被迫重叠时才设（选区几乎占满屏幕时，操作条会回退到选区内部）。
void exclude_from_capture_if_overlapping(HWND hwnd, int x, int y, int w, int h, const RECT& sel) {
  if (hwnd == nullptr) return;
  const bool overlap = x < sel.right && x + w > sel.left && y < sel.bottom && y + h > sel.top;
  if (overlap) ::SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE);
}

void invalidate_frame() {
  if (g.frame != nullptr) ::InvalidateRect(g.frame, nullptr, FALSE);
}
void invalidate_bar() {
  if (g.bar != nullptr) ::InvalidateRect(g.bar, nullptr, FALSE);
}
void invalidate_view() {
  if (g.view != nullptr) ::InvalidateRect(g.view, nullptr, FALSE);
}

// ── 抓帧 ──
// 直接 GDI BitBlt 选区（不走 screenshot::take：整虚屏 20~60ms，30ms 轮询下
// 会卡 UI 线程；选区 BitBlt 只要 2~5ms）。CAPTUREBLT 保留 —— 分层窗口
// （Discord 覆盖层等）必须靠它才抓得到。
bool grab_frame() {
  if (g.w <= 0 || g.h <= 0) return false;
  HDC scr = ::GetDC(nullptr);
  if (scr == nullptr) return false;
  BITMAPINFO bi{};
  bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bi.bmiHeader.biWidth = g.w;
  bi.bmiHeader.biHeight = -g.h;  // 自顶向下
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  bi.bmiHeader.biCompression = BI_RGB;
  void* bits = nullptr;
  HBITMAP dib = ::CreateDIBSection(scr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
  HDC mem = (dib != nullptr) ? ::CreateCompatibleDC(scr) : nullptr;
  bool ok = false;
  if (dib != nullptr && mem != nullptr) {
    ::SelectObject(mem, dib);
    ::BitBlt(mem, 0, 0, g.w, g.h, scr, g.sel.left, g.sel.top, SRCCOPY | CAPTUREBLT);
    std::memcpy(g.frame_buf.data(), bits, static_cast<std::size_t>(g.w) * g.h * 4);
    ok = true;
  }
  if (mem != nullptr) ::DeleteDC(mem);
  if (dib != nullptr) ::DeleteObject(dib);
  ::ReleaseDC(nullptr, scr);
  return ok;
}

// ── 缩略图 ──
// 每缩略行取所覆盖画布行的 RGB 平均（sniplite thumb_update 同款）。
void thumb_update() {
  const int w = g.w;
  const int tw = g.tw;
  if (tw <= 0 || w <= 0) return;
  const int row_span = std::max(w / tw, 1);
  for (; g.trows < g.tcap && (g.trows + 1) * row_span <= g.st.rows; ++g.trows) {
    const int y0 = g.trows * row_span;
    const int y1 = std::min((g.trows + 1) * row_span, g.st.rows);
    uint32_t* d = g.thumb.data() + static_cast<std::size_t>(g.trows) * tw;
    for (int x = 0; x < tw; ++x) {
      const int xa = std::min(x * w / tw, w - 1);
      const int xb = std::min((x + 1) * w / tw, w);
      unsigned long long r = 0, gg = 0, b = 0, n = 0;
      for (int y = y0; y < y1; ++y) {
        const uint32_t* p = g.st.canvas.data() + static_cast<std::size_t>(y) * w;
        for (int i = xa; i < xb; ++i) {
          const uint32_t v = p[i];
          r += v >> 16 & 255;
          gg += v >> 8 & 255;
          b += v & 255;
          ++n;
        }
      }
      d[x] = static_cast<uint32_t>((n > 0 ? r / n : 0) << 16 | (n > 0 ? gg / n : 0) << 8 |
                                   (n > 0 ? b / n : 0));
    }
  }
}

// ── tick ──
void tick() {
  // 暂停 / 输出进行中不抓帧。定时器照跑（一次判断的代价远小于 KillTimer/SetTimer
  // 成对维护「当前间隔」的状态机，恢复时也不会漏设快/慢档）。
  if (g.paused || g.busy) return;
  if (!grab_frame()) return;
  const int rows_before = g.st.rows;
  const int pos_before = g.st.pos;
  const bool lost_before = g.st.lost;
  const bool changed = screenshot::stitch::stitch_frame(g.st, g.frame_buf.data());

  // 采样节奏（3.33.6）：丢帧的根因是「一拍内页面走过一屏」，采样越稀越容易踩中。
  // 丢帧、或这一拍位移已经接近半屏，就切 10ms 快档若干拍 —— 既降低丢帧概率，也让
  // 丢帧后的重新对齐更快（配合 stitch 里的全画布重定位）。
  const int moved = std::max(g.st.rows - rows_before, std::abs(g.st.pos - pos_before));
  if (g.st.lost || moved * 4 >= g.h) {
    g.fast = kFastTicks;
  } else if (g.fast > 0) {
    --g.fast;
  }

  if (changed) {
    g.quiet = 0;
    thumb_update();
    invalidate_bar();
    invalidate_view();
  } else if (g.quiet < kQuietLimit) {
    ++g.quiet;
  }
  // lost 翻转要刷新操作条（提示文字是「滚得太快了」），与画布有没有变化无关。
  // 同时记一行：排查「用户说滚了但没拼上」时，这一行能区分「丢帧」和「根本没滚」。
  if (g.st.lost != lost_before) {
    invalidate_bar();
    debug_log::append(L"screenshot.log",
                      std::string("scroll lost=") + (g.st.lost ? "1" : "0") +
                          " rows=" + std::to_string(g.st.rows) +
                          " pos=" + std::to_string(g.st.pos));
  }

  int interval = kTickMs;
  if (g.fast > 0) {
    interval = kTickFastMs;
  } else if (g.quiet >= kQuietLimit) {
    interval = kTickQuietMs;
  }
  if (interval != g.tick_ms) {
    g.tick_ms = interval;
    ::SetTimer(g.frame, kTimerTick, static_cast<UINT>(interval), nullptr);
  }
}

// ── 输出 / 取消 ──
//
// 三条输出去向与普通截图覆盖层逐条对齐（3.33.3）：
//   复制   = 写剪贴板，also_save 打开时顺带按模板落盘   —— 覆盖层 finish_copy
//   另存为 = 弹「另存为」对话框选路径，取消不结束会话   —— 覆盖层 finish_save
//   贴图   = 直接建贴图窗口，不落盘                     —— 覆盖层 finish_pin
//
// 为什么先拷一份「最终图像」而不是直接调 stitch_finish：那个会改写 State（把扣住的页脚
// 真正补进画布）。用户在「另存为」里点一次取消，会话就再也接不上 —— rows 被补齐之后继续
// 拼接必然重复或错位。这里只读地合成，取消后会话照常滚动。

// 收尾只认 frame：它的 WM_DESTROY 会连带销毁 bar / view（见 scroll_proc）。
// 曾经这里只销毁 frame 而把 bar / view 的句柄直接置空 —— 结果每次会话结束都会在屏幕上
// 留下一块「已拼接 N 行」的提示条和一个缩略图条，永久不被回收。
void finish_session() {
  if (g.frame != nullptr && ::IsWindow(g.frame)) ::DestroyWindow(g.frame);
}

// 画布 + 被扣住的页脚 = 用户看到的最终长图（stitch_finish 的只读版本）。
bool build_final_image(std::vector<uint32_t>& out, int* out_rows) {
  const int w = g.w;
  if (w <= 0 || g.st.rows <= 0 || g.st.canvas.empty()) return false;
  const int rest = g.st.rows - g.st.pos;
  const bool tail = !g.st.lost && rest >= 0 && rest < g.h;
  const int extra = tail ? (g.h - rest) : 0;
  const int rows = g.st.rows + extra;
  out.resize(static_cast<std::size_t>(w) * static_cast<std::size_t>(rows));
  const std::size_t pitch = static_cast<std::size_t>(w);
  std::memcpy(out.data(), g.st.canvas.data(), pitch * g.st.rows * sizeof(uint32_t));
  if (extra > 0) {
    std::memcpy(out.data() + pitch * g.st.rows, g.st.last_frame.data() + pitch * rest,
                pitch * extra * sizeof(uint32_t));
  }
  if (out_rows != nullptr) *out_rows = rows;
  return true;
}

// 只拼了一帧就算「没内容」：与 begin() 的 32×32 下限同一个口径，输出没有意义。
bool final_image_ready(std::vector<uint32_t>& img, int* rows) {
  if (!build_final_image(img, rows)) return false;
  if (*rows <= g.h) {
    gui::toast_queue().push("长截图内容太少，再滚一点再输出", Tone::Neutral);
    return false;
  }
  return true;
}

// 把长图上已做的标注直接合进最终输出（3.34.0）：用户标注过再按复制 / 保存 / 贴图，
// 拿到的就是带标注的图，不必再进一次编辑器。标注坐标就是画布行坐标，pitch 与
// build_final_image 的 w*4 一致；马赛克 / 放大标注从这里取样（desktop = img 自身）。
void compose_annotations(std::vector<uint32_t>& img, int w, int rows) {
  if (g.doc.shapes().empty() || w <= 0 || rows <= 0) return;
  screenshot::RenderContext rc;
  rc.desktop = reinterpret_cast<const uint8_t*>(img.data());
  rc.desktop_pitch = w * 4;
  rc.vx = 0;
  rc.vy = 0;
  rc.vw = w;
  rc.vh = rows;
  rc.dpi = 96;
  screenshot::draw_shapes_on_bgra(img.data(), w, rows, w * 4, rc, g.doc.shapes());
}

void do_copy() {
  if (!g.on || g.busy) return;
  g.busy = true;
  std::vector<uint32_t> img;
  int rows = 0;
  if (!final_image_ready(img, &rows)) {
    g.busy = false;
    return;
  }
  const int w = g.w;
  compose_annotations(img, w, rows);
  std::string copy_error;
  const bool copied =
      screenshot::image_io::copy_bgra(nullptr, img.data(), w, rows, w * 4, copy_error);
  std::wstring saved_path;
  std::string save_error;
  if (g.opt.also_save) {
    const std::wstring target = screenshot::image_io::resolve_target(
        g.opt.save_dir, g.opt.name_template, g.opt.format);
    if (screenshot::image_io::save_bgra(target, img.data(), w, rows, w * 4, g.opt.format,
                                        g.opt.jpeg_quality, save_error)) {
      saved_path = target;
    }
  }
  g.busy = false;
  if (!copied) {
    // 失败就把会话留着：用户还能重按一次或改用「保存为」。
    gui::toast_queue().push("长截图复制失败：" + copy_error, Tone::Danger);
    return;
  }
  if (g.opt.also_save && saved_path.empty()) {
    gui::toast_queue().push("已复制，但保存失败：" + save_error, Tone::Caution);
  } else if (!saved_path.empty()) {
    gui::toast_queue().push("长截图已复制并保存：" + to_utf8(saved_path), Tone::Success);
  } else {
    gui::toast_queue().push("长截图已复制到剪贴板", Tone::Success);
  }
  finish_session();
}

// 会话热键的注销 / 恢复：三处要用（ModalPause、标注编辑进出、WM_DESTROY），
// 各写一份必然在新增键（3.34.0 的 P）上漏掉一处 —— 漏注销的后果是编辑器里按 P
// 被会话吃掉，漏恢复的后果是会话回到前台后暂停键失灵。
void unregister_hotkeys() {
  if (g.frame == nullptr || !::IsWindow(g.frame)) return;
  ::UnregisterHotKey(g.frame, kHotCopy);
  ::UnregisterHotKey(g.frame, kHotCancel);
  ::UnregisterHotKey(g.frame, kHotSaveAs);
  ::UnregisterHotKey(g.frame, kHotPin);
  ::UnregisterHotKey(g.frame, kHotCopyCtrl);
  ::UnregisterHotKey(g.frame, kHotPinP);
  ::UnregisterHotKey(g.frame, kHotPause);
}

// 恢复失败无所谓：按钮仍然可用，且会话很快就结束。
void register_hotkeys_soft() {
  if (g.frame == nullptr || !::IsWindow(g.frame)) return;
  ::RegisterHotKey(g.frame, kHotCopy, 0, VK_RETURN);
  ::RegisterHotKey(g.frame, kHotCancel, 0, VK_ESCAPE);
  ::RegisterHotKey(g.frame, kHotSaveAs, MOD_CONTROL, 'S');
  ::RegisterHotKey(g.frame, kHotPin, MOD_CONTROL, 'T');
  ::RegisterHotKey(g.frame, kHotCopyCtrl, MOD_CONTROL, 'C');
  ::RegisterHotKey(g.frame, kHotPinP, MOD_CONTROL, 'P');
  ::RegisterHotKey(g.frame, kHotPause, MOD_NOREPEAT, 'P');
}

// 弹模态对话框（另存为 / 放弃确认）之前必须做的两件事，作用域结束自动恢复：
//   1) 停抓帧 —— 对话框自己泵消息，30ms 一拍的定时器会把对话框本身拼进画布（永久污染）；
//   2) 摘掉会话热键 —— 否则 Esc / Enter 会被我们的 RegisterHotKey 吃掉，对话框里既不能
//      回车确认也不能 Esc 取消，用户会以为对话框卡死了（实测复现：Esc 反而把会话语义
//      当成「取消长截图」，一次按键同时打两个目标）。
struct ModalPause {
  HWND frame = nullptr;
  explicit ModalPause() {
    if (!g.on || g.frame == nullptr || !::IsWindow(g.frame)) return;
    frame = g.frame;
    ::KillTimer(frame, kTimerTick);
    unregister_hotkeys();
  }
  ~ModalPause() {
    if (frame == nullptr || !::IsWindow(frame)) return;
    register_hotkeys_soft();
    ::SetTimer(frame, kTimerTick, kTickMs, nullptr);
  }
};

void do_save_as() {
  if (!g.on || g.busy) return;
  std::vector<uint32_t> img;
  int rows = 0;
  if (!final_image_ready(img, &rows)) return;
  const int w = g.w;
  compose_annotations(img, w, rows);
  std::wstring dir = g.opt.save_dir;
  if (dir.empty()) dir = screenshot::image_io::pictures_dir();
  const std::wstring suggested =
      screenshot::image_io::default_path(dir, g.opt.name_template, g.opt.format);
  std::wstring path;
  std::string error;
  bool saved = false;
  {
    g.busy = true;
    ModalPause pause;
    path = screenshot::image_io::ask_save_path(g.frame, suggested, g.opt.format);
    if (!path.empty()) {
      saved = screenshot::image_io::save_bgra(path, img.data(), w, rows, w * 4, g.opt.format,
                                              g.opt.jpeg_quality, error);
    }
    g.busy = false;
  }
  if (path.empty()) return;  // 取消不是错误，会话继续
  if (!saved) {
    gui::toast_queue().push("长截图保存失败：" + error, Tone::Danger);
    return;
  }
  gui::toast_queue().push("长截图已保存：" + to_utf8(path), Tone::Success);
  finish_session();
}

void do_pin() {
  if (!g.on || g.busy) return;
  std::vector<uint32_t> img;
  int rows = 0;
  if (!final_image_ready(img, &rows)) return;
  const int w = g.w;
  compose_annotations(img, w, rows);
  const POINT at{g.sel.left, g.sel.top};  // 贴图落在选区原位（finish_session 之后 g.sel 还在，但不依赖它）
  gui::pin_window::Options po;
  po.topmost = g.opt.pin_top;
  po.show_border = g.opt.pin_border;
  // 顺序与覆盖层 finish_pin 同理：**先**收起会话窗口再建贴图 —— 会话窗口是 TOPMOST，
  // 它销毁时的激活变化会把先建好的贴图压到下面。
  finish_session();
  std::string error;
  if (!gui::pin_window::show_pin(img.data(), w, rows, w * 4, at, po, error)) {
    gui::toast_queue().push("贴图失败：" + error, Tone::Danger);
  }
}

void do_cancel() {
  if (!g.on || g.busy) return;  // busy = 已有模态对话框在跑，别在对话框上再叠一个
  // 与覆盖层的 request_cancel 对齐：只在**已有内容**且用户没关掉确认时才问，
  // 默认按钮是「否」（误按 Enter 不会把成果丢掉）。
  if (g.opt.exit_ask && g.st.rows > g.h) {
    const std::wstring msg = L"已拼接 " + std::to_wstring(g.st.rows) + L" 行，放弃？";
    g.busy = true;
    ModalPause pause;  // 确认框是模态的：抓帧与热键都要临时让路（见 ModalPause 注释）
    const int btn = ::MessageBoxW(g.frame, msg.c_str(), L"长截图",
                                  MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2);
    g.busy = false;
    if (btn != IDYES) return;
  }
  finish_session();
}

// 暂停 / 继续（3.34.0）：冻结抓帧，让用户去页面调试、等加载、或只是停下来看清楚。
// 恢复后不需要滚回原处 —— stitch 的全画布重定位（3.33.6）会把新画面接回原位置。
void set_paused(bool paused) {
  if (!g.on || g.paused == paused) return;
  g.paused = paused;
  g.quiet = 0;
  g.fast = 0;
  invalidate_bar();
  debug_log::append(L"screenshot.log",
                    std::string("scroll pause=") + (paused ? "1" : "0"));
}

void toggle_pause() {
  if (!g.on || g.busy) return;
  set_paused(!g.paused);
}

// 进长图标注编辑（3.34.0）：冻结抓帧 → 把画布 materialize 成连续 BGRA → 收起会话三窗、
// 注销热键 → 交给覆盖层的「虚拟画布」。
//
// 为什么不把扣住的页脚也 materialize 进去：页脚不属于画布的增长序列 —— 一旦并进底图，
// 用户返回继续滚动时正文会从页脚之后开始追加，页脚就卡在长图中间了（见 stitch.h 末尾）。
// 标注只针对正文，输出时页脚照旧补在最后。
void on_canvas_finish(void* ctx, bool output_done, bool cancelled);

void do_annotate() {
  if (!g.on || g.busy) return;
  const int w = g.w;
  const int rows = g.st.rows;
  if (w <= 0 || rows <= g.h) {
    gui::toast_queue().push("长截图内容太少，再滚一点再标注", Tone::Neutral);
    return;
  }
  g.busy = true;
  // 与 P 键暂停**完全解耦**：这里停抓帧只是因为编辑器盖住了选区（继续抓会抓到编辑器
  // 自己），**不动 g.paused** —— 用户按过的暂停状态原样保留，也不需要先按暂停。
  g.edit_img.resize(static_cast<std::size_t>(w) * static_cast<std::size_t>(rows) * 4u);
  std::memcpy(g.edit_img.data(), g.st.canvas.data(),
              static_cast<std::size_t>(w) * static_cast<std::size_t>(rows) * 4u);

  // 热键与定时器都要先让路：编辑期间按 P / Enter 不能被会话抢走；抓帧抓到的也只是
  // 被藏起来的会话自己（窗口藏了但屏幕内容还在变，抓了就是污染）。
  unregister_hotkeys();
  ::KillTimer(g.frame, kTimerTick);
  ::ShowWindow(g.frame, SW_HIDE);
  ::ShowWindow(g.bar, SW_HIDE);
  ::ShowWindow(g.view, SW_HIDE);

  gui::screenshot_overlay::Options opt;
  opt.save_dir = g.opt.save_dir;
  opt.name_template = g.opt.name_template;
  opt.format = g.opt.format;
  opt.jpeg_quality = g.opt.jpeg_quality;
  opt.also_save = g.opt.also_save;
  opt.pin_top = g.opt.pin_top;
  opt.pin_border = g.opt.pin_border;
  opt.exit_ask = g.opt.exit_ask;
  // 打开时对准**当前拼接位置**（用户刚看的那一屏），而不是长图顶部 ——
  // 长图几千行，从顶部开始等于让用户自己滚回去找，这是标注流程最大的摩擦点。
  const int focus_row = std::min(std::max(g.st.pos, 0), std::max(rows - 1, 0));
  std::string error;
  if (!gui::screenshot_overlay::begin_canvas_edit(g.edit_img.data(), w, rows, w * 4, focus_row,
                                                  &g.doc, opt, &on_canvas_finish, nullptr, error)) {
    // 起不来就原样恢复会话：用户还能继续滚 / 复制，不能因为一个附加功能把成果锁死。
    if (g.frame != nullptr && ::IsWindow(g.frame)) {
      ::ShowWindow(g.frame, SW_SHOWNA);
      ::ShowWindow(g.bar, SW_SHOWNA);
      ::ShowWindow(g.view, SW_SHOWNA);
      register_hotkeys_soft();
      ::SetTimer(g.frame, kTimerTick, static_cast<UINT>(g.tick_ms), nullptr);
    }
    g.busy = false;
    g.edit_img.clear();
    gui::toast_queue().push("长图标注启动失败：" + error, Tone::Danger);
    return;
  }
  debug_log::append(L"screenshot.log", "scroll annotate enter rows=" + std::to_string(rows));
}

void on_canvas_finish(void* ctx, bool output_done, bool cancelled) {
  (void)ctx;
  (void)cancelled;
  if (!g.on) return;
  g.edit_img.clear();
  if (output_done) {
    // 已经在编辑器里复制/保存/贴图出去了：与直接输出同语义，收尾。
    gui::toast_queue().push("长截图已输出（含标注）", Tone::Success);
    finish_session();
    return;
  }
  // 返回继续拼接：恢复窗口、热键、定时器，以及进入编辑前的暂停状态。
  ::ShowWindow(g.frame, SW_SHOWNA);
  ::ShowWindow(g.bar, SW_SHOWNA);
  ::ShowWindow(g.view, SW_SHOWNA);
  register_hotkeys_soft();
  ::SetTimer(g.frame, kTimerTick, static_cast<UINT>(g.tick_ms), nullptr);
  g.busy = false;
  // 不碰 g.paused：按过 P 的人回来仍是暂停（那是他自己的选择），否则立刻恢复抓帧。
  invalidate_bar();
  debug_log::append(L"screenshot.log", "scroll annotate exit");
  if (!g.paused) {
    // 必须说一句「已经回来了」：在编辑器里滚过滚轮的人会误以为滚轮滚的是页面，
    // 结果页面没动，回到会话后再滚才拼上 —— 不提示的话体感就是「标注完卡住了」。
    gui::toast_queue().push("已返回拼接：滚轮滚页面继续，Enter 输出", Tone::Neutral);
  }
}

// ── 绘制 ──

void draw_frame(HDC dc) {
  Gdiplus::Graphics gfx(dc);
  gfx.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
  const Gdiplus::Color accent(255, 79, 195, 247);  // 与覆盖层同一主题色
  const int x = g.sel.left - g.frame_origin.x;
  const int y = g.sel.top - g.frame_origin.y;
  // 边框必须画在 region 的环上（= 选区**外**那一圈）：选区内部是镂空的，落在里面的
  // 笔画根本不会被绘制 —— 曾经把虚线画在 (x, y, w-1, h-1)，正好整条落在镂空区，
  // 会话跑起来时屏幕上什么边框都看不到。这里外扩 2px，笔画整条落在可见环带里。
  const int out = 2;
  Gdiplus::Pen pen(accent, 2.0f);
  pen.SetDashStyle(Gdiplus::DashStyleDash);
  gfx.DrawRectangle(&pen, Gdiplus::Rect(x - out, y - out, g.w + 2 * out - 1, g.h + 2 * out - 1));
  // 四角方块同样整体外扩，半个方块压在镂空区会被切掉一半。
  const int hs = scaled(8);
  Gdiplus::SolidBrush brush(accent);
  const int corners[4][2] = {
      {x - out - hs, y - out - hs}, {x + g.w + out, y - out - hs},
      {x - out - hs, y + g.h + out}, {x + g.w + out, y + g.h + out}};
  for (const auto& c : corners) {
    gfx.FillRectangle(&brush, Gdiplus::Rect(c[0], c[1], hs, hs));
  }
}

const char* bar_cmd_label(int cmd) {
  switch (cmd) {
    case kCmdCopy:
      return "复制";
    case kCmdSaveAs:
      return "另存为";
    case kCmdPin:
      return "贴图";
    case kCmdAnnotate:
      return "标注";
    case kCmdClose:
      return "关闭";
    default:
      return "";
  }
}

// 按钮第二行印的键位。**必须与 WM_HOTKEY 那张表逐条一致**（改一处等于改两处），
// 文案也照抄覆盖层 shortcut_of_slot（Ctrl+C / Ctrl+S / Ctrl+T / Esc），两边读到的是同一组键。
const char* bar_cmd_key(int cmd) {
  switch (cmd) {
    case kCmdCopy:
      return "Ctrl+C";
    case kCmdSaveAs:
      return "Ctrl+S";
    case kCmdPin:
      return "Ctrl+T";
    case kCmdAnnotate:
      return "";  // 没有全局键位：标注是低频动作，按按钮即可（不给页面添堵）
    case kCmdClose:
      return "Esc";
    default:
      return "";
  }
}

// 操作条布局：按钮从右往左填，最终的**视觉次序照抄覆盖层工具栏尾巴**
// （关闭 → 另存为 → 贴图 → 复制，复制落在最右端），用户的肌肉记忆不用重排。
// 画与命中都只认这一份表 —— 「画在哪就能点哪」，别在两处各算一遍几何。
void layout_bar() {
  g.bar_items.clear();
  const int bh = scaled(kBarBtnH);
  const int by = (g.bar_h - bh) / 2;
  int bx = g.bar_w - scaled(10);
  const struct {
    int cmd;
    int w;
  } defs[] = {{kCmdCopy, 62}, {kCmdPin, 62}, {kCmdSaveAs, 62}, {kCmdAnnotate, 62},
              {kCmdClose, 58}};
  for (const auto& d : defs) {
    const int bw = scaled(d.w);
    bx -= bw;
    g.bar_items.push_back(
        {gui::RectF(static_cast<float>(bx), static_cast<float>(by), static_cast<float>(bw),
                    static_cast<float>(bh)),
         d.cmd});
    bx -= scaled(6);
  }
  g.bar_text_right = bx;  // 状态文字可用的右边界
}

void draw_bar(HDC dc) {
  Gdiplus::Graphics gfx(dc);
  const gui::Palette& p = gui::current_palette();
  const float w = static_cast<float>(g.bar_w);
  const float h = static_cast<float>(g.bar_h);
  const float radius = static_cast<float>(scaled(10));
  // 卡片 + 描边：与覆盖层 draw_toolbar 完全同一套（不透明 —— 浮在任意页面内容上，
  // 半透明会让下方彩色内容影响文字可读性）。圆角靠窗口 region 成形（见 create_windows），
  // 这里是独立顶层窗口，直接画圆角会在四角留下未绘制的像素。
  const gui::RectF card(0.0f, 0.0f, w, h);
  fill_rounded_safe(&gfx, card, p.layer, radius);
  draw_rounded_stroke(&gfx, card, p.stroke_card, radius);

  // 状态文字：键位已经印在按钮上（第二行），这里只说进度与纠偏提示，不再重复键位。
  std::string text;
  const gui::Color* color = &p.text_secondary;
  if (g.paused) {
    // 暂停是用户主动做的动作，文案要直接告诉「怎么继续」，否则用户会以为会话卡住了。
    text = "已暂停 · 按 P 继续";
    color = &p.caution;
  } else if (g.st.lost) {
    text = "滚得太快了，往回滚一点";
    color = &p.caution;
  } else if (g.st.full) {
    text = "已达最大长度";
  } else if (g.st.rows <= g.h) {
    text = "滚动页面拼接 · 复制后结束";
  } else {
    text = "已拼接 " + std::to_string(g.st.rows) + " 行 · 复制后结束";
  }
  const float text_x = static_cast<float>(scaled(14));
  const float text_w = static_cast<float>(g.bar_text_right) - text_x;
  if (text_w > 8.0f) {
    draw_text(&gfx, ellipsize(text, 0, text_w), text_x, 0.0f, 0, *color, true, h);
  }

  // 按钮：两行（名称 + 键位）。hover 提亮（与覆盖层 toolbar 同一组色）。
  for (std::size_t i = 0; i < g.bar_items.size(); ++i) {
    const Session::BarItem& item = g.bar_items[i];
    if (g.bar_hover == static_cast<int>(i)) {
      fill_rounded_safe(&gfx, item.rect, p.control_hover, static_cast<float>(scaled(5)));
    }
    const std::string label = bar_cmd_label(item.cmd);
    const std::string key = bar_cmd_key(item.cmd);
    // 两行各自在自己的半区里垂直居中：名称偏上、键位偏下（键位小一号、次级色）。
    const float half = item.rect.h / 2.0f;
    const float lw = measure_text(label, 0);
    const float kw = measure_text(key, 5);
    draw_text(&gfx, label, item.rect.x + (item.rect.w - lw) / 2.0f, item.rect.y + 1.0f, 0,
              p.text_primary, true, key.empty() ? item.rect.h - 2.0f : half - 1.0f);
    if (!key.empty()) {
      draw_text(&gfx, key, item.rect.x + (item.rect.w - kw) / 2.0f, item.rect.y + half - 1.0f, 5,
                p.text_tertiary, true, half + 1.0f);
    }
  }
}

// 放大查看的内容（3.33.6）：竖向 1:1、横向按列平均压到缩略图宽度。
// 为什么要它：总览把整张长图压成几百 px，细节全糊了 —— 用户没法核对「这一段有没有
// 重复/错位」，而这正是长截图最容易出问题的地方。放大后一行就是一像素，能直接看出来。
void build_loupe() {
  const int tw = g.tw;
  const int w = g.w;
  if (tw <= 0 || w <= 0 || g.view_h <= 0) return;
  const int rows = g.st.rows;
  const int from = std::min(std::max(g.loupe_row, 0), std::max(rows - 1, 0));
  if (from == g.loupe_cache_row && rows == g.loupe_cache_rows &&
      static_cast<int>(g.loupe_buf.size()) == g.tw * g.view_h) {
    return;  // 没变就不重建（拖动时每帧都重建会白烧 CPU）
  }
  g.loupe_buf.assign(static_cast<std::size_t>(tw) * g.view_h, 0x00202020u);
  const int span = std::max(w / tw, 1);
  for (int y = 0; y < g.view_h; ++y) {
    const int src_y = from + y;
    if (src_y >= rows) break;
    const uint32_t* src = g.st.canvas.data() + static_cast<std::size_t>(src_y) * w;
    uint32_t* dst = g.loupe_buf.data() + static_cast<std::size_t>(y) * tw;
    for (int x = 0; x < tw; ++x) {
      const int xa = std::min(x * w / tw, w - 1);
      const int xb = std::min(xa + span, w);
      unsigned long long r = 0, gg = 0, b = 0;
      for (int i = xa; i < xb; ++i) {
        const uint32_t v = src[i];
        r += v >> 16 & 255;
        gg += v >> 8 & 255;
        b += v & 255;
      }
      const unsigned long long n = static_cast<unsigned long long>(std::max(xb - xa, 1));
      dst[x] = static_cast<uint32_t>((r / n) << 16 | (gg / n) << 8 | (b / n));
    }
  }
  g.loupe_cache_row = from;
  g.loupe_cache_rows = rows;
}

// 总览里 y 位置对应哪一行画布（0..rows-1）。
int row_at_view_y(int y) {
  const int h = std::max(g.view_h, 1);
  const int rows = std::max(g.st.rows, 1);
  const int yy = std::min(std::max(y, 0), h - 1);
  return std::min(static_cast<int>(static_cast<long long>(yy) * rows / h), rows - 1);
}

void draw_view(HDC dc) {
  const int w = g.view_w;
  const int h = g.view_h;
  const gui::Palette& p = gui::current_palette();
  Gdiplus::Graphics gfx(dc);
  fill_rect(&gfx, gui::RectF(0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h)), p.layer);

  BITMAPINFO bi{};
  bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bi.bmiHeader.biWidth = g.tw;
  bi.bmiHeader.biHeight = -h;
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  bi.bmiHeader.biCompression = BI_RGB;

  if (g.loupe) {
    build_loupe();
    if (!g.loupe_buf.empty()) {
      ::SetDIBitsToDevice(dc, 0, 0, g.tw, h, 0, 0, 0, static_cast<UINT>(h), g.loupe_buf.data(), &bi,
                          DIB_RGB_COLORS);
    }
    // 放大态：上下两条主题色边 + 行号，告诉用户「这不是总览」
    fill_rect(&gfx, gui::RectF(0.0f, 0.0f, static_cast<float>(w), 2.0f), p.accent);
    fill_rect(&gfx, gui::RectF(0.0f, static_cast<float>(h - 2), static_cast<float>(w), 2.0f),
              p.accent);
    // 底部行号 + 顶部「怎么退出去」—— 放大态只有这两行说明，不给提示用户只能猜。
    fill_rect(&gfx, gui::RectF(0.0f, static_cast<float>(h - scaled(20)), static_cast<float>(w),
                               static_cast<float>(scaled(18))),
              p.layer);
    fill_rect(&gfx, gui::RectF(0.0f, 2.0f, static_cast<float>(w), static_cast<float>(scaled(16))),
              p.layer);
    const std::string label =
        "第 " + std::to_string(std::min(std::max(g.loupe_row, 0), std::max(g.st.rows - 1, 0)) + 1) +
        " 行 / " + std::to_string(g.st.rows);
    const float lw = measure_text(label, 5);
    draw_text(&gfx, label, (static_cast<float>(w) - lw) / 2.0f, static_cast<float>(h - scaled(20)),
              5, p.text_primary, false, 0.0f);
    const std::string hint = "双击返回总览";
    const float hw = measure_text(hint, 5);
    draw_text(&gfx, hint, (static_cast<float>(w) - hw) / 2.0f, 2.0f, 5, p.text_tertiary, false, 0.0f);
    return;
  }

  const int shown = std::min(g.trows, h);
  if (shown > 0 && !g.thumb.empty()) {
    bi.bmiHeader.biHeight = -shown;
    ::SetDIBitsToDevice(dc, 0, 0, g.tw, shown, 0, 0, 0, shown, g.thumb.data(), &bi, DIB_RGB_COLORS);
  }
  // 当前视口位置标记（画布 pos 行处一条主题色线）
  if (!g.st.lost && g.st.rows > 0 && g.trows > 0) {
    const int y = static_cast<int>(static_cast<double>(g.st.pos) * g.trows / g.st.rows);
    if (y >= 0 && y < h) {
      fill_rect(&gfx, gui::RectF(0.0f, static_cast<float>(y), static_cast<float>(w), 2.0f),
                p.accent);
    }
  }
  // 高度读数（贴底居中，同样压底）
  fill_rect(&gfx, gui::RectF(0.0f, static_cast<float>(h - scaled(20)), static_cast<float>(w),
                             static_cast<float>(scaled(18))),
            p.layer);
  const std::string label = std::to_string(g.st.rows) + " px";
  const float lw = measure_text(label, 5);
  draw_text(&gfx, label, (static_cast<float>(w) - lw) / 2.0f, static_cast<float>(h - scaled(20)), 5,
            p.text_secondary, false, 0.0f);
}

// ── 窗口过程 ──

// 会话期间的低级鼠标钩子：只吃右键（DOWN + UP），转成 kMsgScrollCancel。
// 为什么需要它：选区在帧窗口里是镂空的，选区内的右键会直接落到页面（弹出浏览器右键菜单）。
// 这里吞掉 DOWN/UP 两条，页面既收不到右键菜单、我们也能像覆盖层一样「右键即取消」。
// 代价（与热键同性质）：会话这几十秒内，**任何**窗口上的右键都会被吃掉 —— 会话是显式模态
// 操作，这个取舍与覆盖层一致（覆盖层整屏占住时同样是它先收到右键）。
LRESULT CALLBACK session_mouse(int code, WPARAM wp, LPARAM lp) {
  if (code == HC_ACTION && (wp == WM_RBUTTONDOWN || wp == WM_RBUTTONUP)) {
    HWND frame = g.frame;
    if (frame != nullptr && ::IsWindow(frame)) {
      if (wp == WM_RBUTTONUP) ::PostMessageW(frame, kMsgScrollCancel, 0, 0);
      return 1;  // 吞掉：不让页面弹右键菜单，也不让别的窗口收到
    }
  }
  return ::CallNextHookEx(nullptr, code, wp, lp);
}

LRESULT CALLBACK scroll_proc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
  // 会话期间键盘必须留给正在滚动的页面：点提示条上的「保存」、或点到选区外的边框，
  // 都不能把激活权抢过来。抢走的后果不是「界面闪一下」——WM_MOUSEWHEEL 发给
  // **前台/焦点窗口**，焦点一落到本进程，滚轮就再也到不了页面，用户看到的是
  // 「长截图打开了，但怎么滚都没反应」（3.33.1 修的正是这个）。
  if (m == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
  // 右键取消（3.33.8）：与普通截图覆盖层同一手势（覆盖层的 WM_RBUTTONUP → request_cancel）。
  // 落到本窗口的（边框环带 / 操作条 / 预览条）直接取消；选区内部的右键由低级鼠标钩子
  // 拦住（见 session_mouse），它只投递 kMsgScrollCancel 到这里 —— 钩子里不做任何慢活。
  if (m == kMsgScrollCancel || (m == WM_RBUTTONUP && (h == g.frame || h == g.bar || h == g.view))) {
    do_cancel();
    return 0;
  }
  if (h == g.bar && m == WM_PAINT) {
    PAINTSTRUCT ps;
    HDC dc = ::BeginPaint(h, &ps);
    draw_bar(dc);
    ::EndPaint(h, &ps);
    return 0;
  }
  if (h == g.view && m == WM_PAINT) {
    PAINTSTRUCT ps;
    HDC dc = ::BeginPaint(h, &ps);
    draw_view(dc);
    ::EndPaint(h, &ps);
    return 0;
  }
  if (h == g.frame && m == WM_PAINT) {
    PAINTSTRUCT ps;
    HDC dc = ::BeginPaint(h, &ps);
    draw_frame(dc);
    ::EndPaint(h, &ps);
    return 0;
  }
  // 缩略图条：**双击**在「总览 ↔ 放大」之间切换，放大态下按住上下拖动浏览细节。
  // 单击一律不做事（3.33.8）：之前是单击就切，用户点一下去看内容会突然放大、再点又跳回，
  // 观感是「莫名放大 + 闪烁」。双击是图片查看器的通用手势，不会误触。
  // 为什么是「双击 + 拖动」而不是滚轮：会话窗口是 NOACTIVATE 的，**收不到 WM_MOUSEWHEEL**
  // （滚轮只发给前台/焦点窗口 —— 这正是长截图能让页面滚起来的前提），所以滚轮在这儿不可用。
  if (h == g.view && m == WM_LBUTTONDOWN) {
    ::SetCapture(h);
    g.view_drag_y = static_cast<short>(HIWORD(lp));
    g.view_drag_row = g.loupe_row;
    g.view_dragging = false;
    return 0;
  }
  if (h == g.view && m == WM_MOUSEMOVE && ::GetCapture() == h) {
    const int y = static_cast<short>(HIWORD(lp));
    const int dy = y - g.view_drag_y;
    if (!g.view_dragging && std::abs(dy) >= 3) g.view_dragging = true;  // 手抖不算拖动
    if (g.view_dragging && g.loupe) {
      // 内容跟手：往下拖看到画布更前面的内容。
      const int rows = std::max(g.st.rows, 1);
      g.loupe_row = std::min(std::max(g.view_drag_row - dy, 0), rows - 1);
      invalidate_view();
    }
    return 0;
  }
  if (h == g.view && m == WM_LBUTTONUP) {
    const int y = static_cast<short>(HIWORD(lp));
    ::ReleaseCapture();
    const bool dragged = g.view_dragging;
    g.view_dragging = false;
    if (dragged) return 0;
    const ULONGLONG now = ::GetTickCount64();
    const bool dbl = g.view_click_ms != 0 &&
                     now - g.view_click_ms <= static_cast<ULONGLONG>(::GetDoubleClickTime()) &&
                     std::abs(y - g.view_click_y) < 8;
    if (dbl) {
      g.view_click_ms = 0;
      g.loupe = !g.loupe;
      if (g.loupe) g.loupe_row = row_at_view_y(y);
      invalidate_view();
      debug_log::append(L"screenshot.log",
                        std::string("scroll loupe=") + (g.loupe ? "1" : "0") +
                            " row=" + std::to_string(g.loupe_row));
    } else {
      g.view_click_ms = now;
      g.view_click_y = y;
    }
    return 0;
  }

  // 操作条：悬停提亮 + 点击分发（命中只认 layout_bar 那一份几何）
  if (h == g.bar && m == WM_MOUSEMOVE) {
    TRACKMOUSEEVENT tme{};
    tme.cbSize = sizeof(tme);
    tme.dwFlags = TME_LEAVE;
    tme.hwndTrack = h;
    ::TrackMouseEvent(&tme);
    const float px = static_cast<float>(static_cast<short>(LOWORD(lp)));
    const float py = static_cast<float>(static_cast<short>(HIWORD(lp)));
    int hover = -1;
    for (std::size_t i = 0; i < g.bar_items.size(); ++i) {
      if (g.bar_items[i].rect.contains(px, py)) {
        hover = static_cast<int>(i);
        break;
      }
    }
    if (hover != g.bar_hover) {
      g.bar_hover = hover;
      invalidate_bar();
    }
    return 0;
  }
  if (h == g.bar && m == WM_MOUSELEAVE) {
    if (g.bar_hover != -1) {
      g.bar_hover = -1;
      invalidate_bar();
    }
    return 0;
  }
  if (h == g.bar && m == WM_LBUTTONUP) {
    const float px = static_cast<float>(static_cast<short>(LOWORD(lp)));
    const float py = static_cast<float>(static_cast<short>(HIWORD(lp)));
    for (const Session::BarItem& item : g.bar_items) {
      if (!item.rect.contains(px, py)) continue;
      switch (item.cmd) {
        case kCmdCopy:
          do_copy();
          return 0;
        case kCmdSaveAs:
          do_save_as();
          return 0;
        case kCmdPin:
          do_pin();
          return 0;
        case kCmdAnnotate:
          do_annotate();
          return 0;
        case kCmdClose:
          do_cancel();
          return 0;
        default:
          return 0;
      }
    }
    return 0;
  }
  if (h == g.frame) {
    switch (m) {
      case WM_HOTKEY:
        // 与覆盖层同一张表：Enter / Ctrl+C = 复制，Ctrl+S = 另存为，Ctrl+T / Ctrl+P = 贴图，
        // Esc = 取消（见文件头的 kHot* 注释）。
        if (wp == kHotCopy || wp == kHotCopyCtrl) do_copy();
        if (wp == kHotSaveAs) do_save_as();
        if (wp == kHotPin || wp == kHotPinP) do_pin();
        if (wp == kHotPause) toggle_pause();
        if (wp == kHotCancel) do_cancel();
        return 0;
      case WM_TIMER:
        if (wp == kTimerTick) tick();
        return 0;
      case WM_DESTROY: {
        unregister_hotkeys();
        // 右键钩子必须在这里摘掉：它会挡住全系统的右键，残留就会让用户「右键失灵」。
        if (g.mouse_hook != nullptr) {
          ::UnhookWindowsHookEx(g.mouse_hook);
          g.mouse_hook = nullptr;
        }
        // 提示条与缩略图条一并销毁：它们是独立顶层窗口，只销毁 frame 会把这两块
        // 界面永久留在屏幕上（曾经每次会话结束都泄漏两个窗口）。
        const HWND bar = g.bar;
        const HWND view = g.view;
        g.bar = nullptr;
        g.view = nullptr;
        if (bar != nullptr && ::IsWindow(bar)) ::DestroyWindow(bar);
        if (view != nullptr && ::IsWindow(view)) ::DestroyWindow(view);
        // 会话结束留一行：rows 与选区高 h 的关系就是「滚动手势有没有被接住」的结论
        // （rows == h 表示一帧都没拼进去）。用户回贴日志时这一行最有信息量。
        {
          char line[96];
          std::snprintf(line, sizeof(line), "scroll end rows=%d h=%d lost=%d",
                        g.st.rows, g.st.h, g.st.lost ? 1 : 0);
          debug_log::append(L"screenshot.log", line);
        }
        screenshot::stitch::free_all(g.st);
        g.frame = nullptr;
        g.on = false;
        g.quiet = 0;
        g.fast = 0;
        g.tick_ms = kTickMs;
        g.busy = false;
        g.paused = false;
        g.doc = gui::annot_math::Doc{};
        g.edit_img.clear();
        g.bar_items.clear();
        g.bar_hover = -1;
        g.loupe = false;
        g.loupe_row = 0;
        g.loupe_cache_row = -1;
        g.loupe_cache_rows = -1;
        g.loupe_buf.clear();
        g.view_dragging = false;
        g.view_click_ms = 0;
        g.view_click_y = 0;
        gui::runtime::invalidate();
        return 0;
      }
      default:
        break;
    }
  }
  return ::DefWindowProcW(h, m, wp, lp);
}

// ── begin 内部 ──

bool create_windows(const RECT& sel, std::string& error) {
  static bool class_registered = false;
  if (!class_registered) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &scroll_proc;
    wc.hInstance = ::GetModuleHandleW(nullptr);
    wc.lpszClassName = kScrollClass;
    if (::RegisterClassExW(&wc) == 0) {
      error = "长截图窗口类注册失败";
      return false;
    }
    class_registered = true;
  }

  const RECT vr = screenshot::virtual_rect();
  const int vw = vr.right - vr.left;
  const int vh = vr.bottom - vr.top;

  // 三个窗口的扩展样式照搬 sniplite 的 make()：
  //   WS_EX_NOACTIVATE —— 绝不抢激活权。这是长截图能不能滚的**决定性**一条：
  //     WM_MOUSEWHEEL 发给前台 / 焦点窗口而不是「光标下的窗口」，帧窗口一旦拿到焦点
  //     （覆盖层销毁后系统会把激活权交给本进程下一个可激活的顶层窗口，全屏 POPUP 的
  //     帧窗口正是首选），滚轮就再也到不了页面 —— 用户看到的是「长截图开着但滚不动」。
  //   WS_EX_TOOLWINDOW —— 不占 Alt+Tab / 任务栏，会话是临时浮层。
  //   WS_EX_TOPMOST —— 盖在被滚的页面上。
  const DWORD kFloatEx = WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE;
  g.frame_origin = {vr.left, vr.top};
  g.frame = ::CreateWindowExW(kFloatEx, kScrollClass, L"", WS_POPUP, vr.left, vr.top, vw, vh,
                              nullptr, nullptr, nullptr, nullptr);
  if (g.frame == nullptr) {
    error = "长截图主窗口创建失败";
    return false;
  }
  // 环形 region：全屏减选区内孔 —— 只有边框这一圈由我们绘制（选区内部不画不挡）。
  // region 由系统持有，窗口销毁时自动释放。
  HRGN all = ::CreateRectRgn(0, 0, vw, vh);
  HRGN hole = ::CreateRectRgn(sel.left - vr.left, sel.top - vr.top, sel.right - vr.left,
                              sel.bottom - vr.top);
  HRGN ring = ::CreateRectRgn(0, 0, 0, 0);
  ::CombineRgn(ring, all, hole, RGN_DIFF);
  ::DeleteObject(all);
  ::DeleteObject(hole);
  ::SetWindowRgn(g.frame, ring, TRUE);
  // 这个窗口**不设** WDA_EXCLUDEFROMCAPTURE：它是环形（选区被 region 挖空），画笔画全在
  // 选区之外，而抓帧只 BitBlt 选区 —— 从几何上就不会入镜。反过来，设了它会让窗口在
  // 「靠抓屏的显示链」上（远程桌面 / 投屏 / 第三方远控）整体不可见（见下方 helper 注释）。
  // 键位：与覆盖层那张表逐条一致（文件头 kHot* 注释）。Enter / Esc 是硬要求 ——
  // 注册失败就直接放弃会话并说清真因；四个 Ctrl 组合是 best-effort：被别的软件占了
  // 也不能让长截图起不来，只记一行日志（按钮仍然可点）。
  if (!::RegisterHotKey(g.frame, kHotCopy, 0, VK_RETURN)) {
    error = "复制热键（Enter）注册失败，可能被别的程序占用";
    return false;
  }
  if (!::RegisterHotKey(g.frame, kHotCancel, 0, VK_ESCAPE)) {
    ::UnregisterHotKey(g.frame, kHotCopy);
    error = "取消热键（Esc）注册失败，可能被别的程序占用";
    return false;
  }
  const struct {
    int id;  // RegisterHotKey 的 id 形参是 int（常量窄化合法，变量要显式转换）
    UINT mod;
    UINT vk;
    const char* name;
  } ctrl_keys[] = {{static_cast<int>(kHotCopyCtrl), MOD_CONTROL, 'C', "Ctrl+C"},
                   {static_cast<int>(kHotSaveAs), MOD_CONTROL, 'S', "Ctrl+S"},
                   {static_cast<int>(kHotPin), MOD_CONTROL, 'T', "Ctrl+T"},
                   {static_cast<int>(kHotPinP), MOD_CONTROL, 'P', "Ctrl+P"}};
  for (const auto& k : ctrl_keys) {
    if (!::RegisterHotKey(g.frame, k.id, k.mod, k.vk)) {
      debug_log::append(L"screenshot.log",
                        std::string("scroll: ") + k.name + " 注册失败（按钮仍可用）");
    }
  }
  // 暂停 / 继续（3.34.0）：P 单独注册，best-effort（被占用时暂停按钮照样能点）。
  if (!::RegisterHotKey(g.frame, kHotPause, MOD_NOREPEAT, 'P')) {
    debug_log::append(L"screenshot.log", "scroll: P 注册失败（暂停按钮仍可用）");
  }

  // 右键取消的兜底（3.33.8）：帧窗口的 region 把选区挖空了，选区内的右键本来直接落到页面上，
  // 所以这里挂一个**只在会话期间存在**的低级鼠标钩子，把右键吞掉并投递取消。
  // 为什么不用「选区上盖一层透明点击窗」：分层透明窗口默认对点击是穿透的（实测 alpha=1
  // 与色键 + WM_NCHITTEST 都收不到点击），要做成可点需要 per-pixel alpha 的
  // UpdateLayeredWindow，成本与风险都比这个钩子大。
  // 钩子回调只做「判断 + PostMessage」，不做任何慢活（见 hotkey_host.h 第 1 条）。
  g.mouse_hook = ::SetWindowsHookExW(WH_MOUSE_LL, session_mouse, ::GetModuleHandleW(nullptr), 0);
  if (g.mouse_hook == nullptr) {
    debug_log::append(L"screenshot.log", "scroll: 右键取消钩子安装失败（Esc / 关闭按钮仍可用）");
  }

  // 操作条：选区下方，空间不够翻到上方，再不够塞进选区内部（覆盖层锚定同款回退）。
  // 宽度下限按按钮总宽算 —— 选区很窄时宁可溢出一点，也不能把按钮挤没（那是唯一的输出入口）。
  const int gap = scaled(8);
  const int bar_h = scaled(kBarH);
  // 五个按钮（复制 / 贴图 / 另存为 / 标注 / 关闭）+ 间距 + 边距。
  const int bar_min = scaled(62 * 4 + 58 + 4 * 6 + 20);
  const int bar_w = std::min(std::max(scaled(kBarW), bar_min), std::max(vw, bar_min));
  int bar_x = sel.left;
  int bar_y = sel.bottom + gap;
  if (bar_y + bar_h > vr.bottom) bar_y = sel.top - gap - bar_h;
  if (bar_y < vr.top) bar_y = sel.top + (g.h - bar_h) / 2;
  if (bar_x + bar_w > vr.right) bar_x = vr.right - bar_w;
  if (bar_x < vr.left) bar_x = vr.left;
  g.bar_w = bar_w;
  g.bar_h = bar_h;
  layout_bar();
  // 操作条要收点击（四个按钮），所以不加 WS_EX_TRANSPARENT；NOACTIVATE 保证点了也不抢焦点。
  g.bar = ::CreateWindowExW(kFloatEx, kScrollClass, L"", WS_POPUP, bar_x, bar_y, bar_w, bar_h,
                            nullptr, nullptr, nullptr, nullptr);
  if (g.bar == nullptr) {
    error = "长截图操作条创建失败";
    return false;
  }
  // 圆角靠 region 成形：这是独立顶层窗口（不像覆盖层画在整屏后备位图上），
  // 直接画圆角会在四角留下未绘制像素。
  {
    const int r = scaled(10);
    HRGN bar_region = ::CreateRoundRectRgn(0, 0, bar_w + 1, bar_h + 1, r * 2, r * 2);
    if (bar_region != nullptr) ::SetWindowRgn(g.bar, bar_region, TRUE);
  }
  exclude_from_capture_if_overlapping(g.bar, bar_x, bar_y, bar_w, bar_h, sel);

  // 缩略图条：选区右缘，空间不够翻到左缘。
  const int view_w = scaled(kViewW);
  int view_x = sel.right + gap;
  if (view_x + view_w > vr.right) view_x = sel.left - gap - view_w;
  g.view_w = view_w;
  g.view_h = g.h;
  g.view = ::CreateWindowExW(kFloatEx, kScrollClass, L"", WS_POPUP, view_x, sel.top, view_w, g.h,
                             nullptr, nullptr, nullptr, nullptr);
  if (g.view == nullptr) {
    error = "长截图预览条创建失败";
    return false;
  }
  exclude_from_capture_if_overlapping(g.view, view_x, sel.top, view_w, g.h, sel);
  return true;
}

}  // namespace

bool begin(const RECT& sel, const Options& opt, std::string& error) {
  if (g.on) return false;
  if (sel.right - sel.left < 32 || sel.bottom - sel.top < 32) {
    error = "选区太小，长截图至少需要 32×32";
    return false;
  }
  g.sel = sel;
  g.w = sel.right - sel.left;
  g.h = sel.bottom - sel.top;
  g.opt = opt;
  g.frame_buf.assign(static_cast<std::size_t>(g.w) * g.h, 0);
  if (!screenshot::stitch::start(g.st, g.w, g.h)) {
    error = "长截图画布初始化失败";
    return false;
  }
  // 拼接策略（3.34.0，设置页「截图 → 行为」）：顶部固定区默认开，侧栏继承默认关。
  g.st.sticky_top = g.opt.stitch_sticky_top;
  g.st.side_fixed = g.opt.stitch_side_fixed;
  g.tw = std::max(scaled(kViewW) - scaled(12), 8);
  g.tcap = kThumbMaxRows;
  g.thumb.assign(static_cast<std::size_t>(g.tw) * g.tcap, 0);
  g.trows = 0;
  g.quiet = 0;
  g.busy = false;
  g.bar_hover = -1;
  g.bar_items.clear();
  g.paused = false;
  g.doc = gui::annot_math::Doc{};
  g.edit_img.clear();

  // 抓一次全屏拿显示器清单（DPI scale 用）+ 首帧（此刻页面与刚才的截图一致）。
  {
    screenshot::Snapshot snap;
    std::string err;
    if (!screenshot::take("auto", snap, err)) {
      error = "长截图首帧抓取失败：" + err;
      return false;
    }
    g.tiles = snap.tiles;
    screenshot::copy_rect(snap, sel, g.frame_buf.data(), g.w * 4);
    screenshot::free_snapshot(snap);
  }

  if (!create_windows(sel, error)) return false;

  if (!screenshot::stitch::stitch_frame(g.st, g.frame_buf.data())) {
    error = "长截图首帧入画布失败";
    end();
    return false;
  }
  thumb_update();
  invalidate_bar();
  invalidate_view();

  ::ShowWindow(g.frame, SW_SHOWNA);
  ::ShowWindow(g.bar, SW_SHOWNA);
  ::ShowWindow(g.view, SW_SHOWNA);
  invalidate_frame();  // 边框在 region 环上，必须明确重绘一次（否则首帧只有空白）
  ::SetTimer(g.frame, kTimerTick, kTickMs, nullptr);
  // 诊断行 1：`fg_self=1` 说明激活权落到了本进程的会话窗口上 —— 那正是「长截图开着却
  // 滚不动」的成因（WM_MOUSEWHEEL 只发给前台/焦点窗口）。修复后这里应恒为 0。
  {
    const HWND fg = ::GetForegroundWindow();
    const int fg_self = (fg != nullptr && (fg == g.frame || fg == g.bar || fg == g.view)) ? 1 : 0;
    char line[96];
    std::snprintf(line, sizeof(line), "scroll begin sel=%ldx%ld fg_self=%d",
                  static_cast<long>(g.w), static_cast<long>(g.h), fg_self);
    debug_log::append(L"screenshot.log", line);
  }
  // 诊断行 2：会话 UI 的实际几何（3.33.7）。用户报「操作条 / 预览条没出现」时靠这行分诊：
  //   · 窗口矩形为 0 或落在虚屏之外 → 是我们自己的摆放 bug；
  //   · 矩形正常 → 窗口画了但显示端看不到，多半是 WDA_EXCLUDEFROMCAPTURE 在**靠抓屏的
  //     显示链**（远程桌面 / 投屏 / 第三方远控）上把这三个窗口整个滤掉了。
  {
    const RECT vr = screenshot::virtual_rect();
    RECT br{};
    RECT vwr{};
    ::GetWindowRect(g.bar, &br);
    ::GetWindowRect(g.view, &vwr);
    char line[288];
    std::snprintf(line, sizeof(line),
                  "scroll ui dpi=%.2f vscr=(%ld,%ld,%ld,%ld) bar=(%ld,%ld,%ld,%ld) "
                  "view=(%ld,%ld,%ld,%ld)",
                  static_cast<double>(dpi_scale()), static_cast<long>(vr.left),
                  static_cast<long>(vr.top), static_cast<long>(vr.right),
                  static_cast<long>(vr.bottom), static_cast<long>(br.left),
                  static_cast<long>(br.top), static_cast<long>(br.right - br.left),
                  static_cast<long>(br.bottom - br.top), static_cast<long>(vwr.left),
                  static_cast<long>(vwr.top), static_cast<long>(vwr.right - vwr.left),
                  static_cast<long>(vwr.bottom - vwr.top));
    debug_log::append(L"screenshot.log", line);
  }
  g.on = true;
  gui::toast_queue().push("长截图：滚动页面拼接，Ctrl+C 复制 / Esc 取消", Tone::Neutral);
  gui::runtime::invalidate();
  return true;
}

void end() {
  if (g.frame != nullptr && ::IsWindow(g.frame)) ::DestroyWindow(g.frame);
}

bool active() { return g.on; }
HWND hwnd() { return g.frame; }

}  // namespace gui::screenshot_scroll
