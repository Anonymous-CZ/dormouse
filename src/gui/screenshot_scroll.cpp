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
#include "gui/screenshot_math.h"
#include "gui/screenshot_naming.h"
#include "gui/screenshot_overlay.h"
#include "gui/shot_toolbar.h"
#include "gui/shot_toolbar_config.h"
#include "gui/shot_toolbar_order.h"
#include "gui/theme.h"
#include "gui/ui_ids.h"
#include "gui/widgets.h"
#include "screenshot/annot.h"
#include "screenshot/capture.h"
#include "screenshot/image_io.h"
#include "screenshot/stitch.h"

namespace gui::screenshot_scroll {

namespace {

namespace sm = gui::screenshot_math;
namespace am = gui::annot_math;
namespace tcfg = gui::shot_toolbar_config;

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
// 标注撤销/重做（3.35.0）：工具条上写了这两个键位就必须真注册，否则文案是假的。
constexpr UINT_PTR kHotUndo = 0x5007;      // Ctrl+Z
constexpr UINT_PTR kHotRedo = 0x5008;      // Ctrl+Y
// 标注工具 / 颜色 / 线宽的键盘（3.35.1）：**逐条照抄覆盖层**那张表 —— Ctrl+1..9 选工具、
// Shift+1..9 选颜色、Ctrl+[ / Ctrl+] 调线宽。只注册前 9 个工具（聚光灯 / 放大没有数字键，
// 与覆盖层一致）。线宽用 Ctrl+组合而不是裸 [ ]：会话期间用户还在页面上打字，裸括号会被我们吃掉。
constexpr UINT_PTR kHotToolFirst = 0x5010;   // +0..8：Ctrl+1..9
constexpr UINT_PTR kHotColorFirst = 0x5020;  // +0..8：Shift+1..9
constexpr UINT_PTR kHotThickMinus = 0x5030;  // Ctrl+[
constexpr UINT_PTR kHotThickPlus = 0x5031;   // Ctrl+]
// 缩略图滚动条跳转（3.35.6）：驱动页面滚动到目标画布行的状态机节拍。
constexpr UINT_PTR kJumpTimer = 0x5009;

// 可配置 chord 热键 id 基址（3.42.0）：id = kHotItemBase + ItemId。
constexpr UINT_PTR kHotItemBase = 0x5100;

// 下方映射区定义的辅助函数（热键注册 / 注销先用，故先声明）。
int item_tool_index(tcfg::ItemId id);
int item_slot(tcfg::ItemId id);
int barcmd_of_item(tcfg::ItemId id);
tcfg::ItemId item_of_barcmd(int cmd);
bool bar_item_shown(const tcfg::Item& it);

// 操作条：按钮做成**两行**（名称 + 快捷键），否则用户看不到「按哪个键能干这件事」——
// 覆盖层工具栏靠 hover 浮层提示键位，这里没有浮层空间，就把键位常驻印在按钮上。
// 高度因此比覆盖层的 30px 级按钮高一档（46 条 / 36 按钮）。
constexpr int kBarH = 46;      // 工具条高下限（逻辑像素；图标按钮 30 + 内边距 8×2）
constexpr int kViewW = 140;    // 缩略图条宽（逻辑像素）
constexpr int kThumbMaxRows = 4000;  // 缩略图行上限（预览条放得下的量）

const wchar_t* kScrollClass = L"dormouse.screenshot_scroll";

// 工具条上的动作类命令（其余格子是标注工具 / 颜色 / 线宽，命中后只改当前笔刷）。
// 语义与覆盖层 finish_copy / finish_save / finish_pin / request_cancel 对齐。
//
// 3.35.0：操作条升级为**常驻标注工具条**（不再有「标注」按钮、不再打开全屏编辑器）。
// 3.34.1 的经验：暂停不做按钮（只留 P 键），否则用户会以为「必须先暂停才能标注」。
enum BarCmd {
  kCmdNone = 0,
  kCmdCopy = 1,
  kCmdSaveAs,
  kCmdPin,
  kCmdUndo,
  kCmdRedo,
  kCmdClear,
  kCmdClose
};

// 会话窗口自有消息：低级鼠标钩子捕获右键后投递到 frame（钩子里不能直接弹确认框）。
constexpr UINT kMsgScrollCancel = WM_APP + 0x62;
// 直接标注（3.35.0）：钩子把「选区内的左键 + 移动 + 抬起」投递到 frame。
// 坐标在 wParam/lParam 里（屏幕坐标，虚屏原点可能为负，不能挤进 16 位 MAKELPARAM）。
constexpr UINT kMsgAnnotDown = WM_APP + 0x63;
constexpr UINT kMsgAnnotMove = WM_APP + 0x64;
constexpr UINT kMsgAnnotUp = WM_APP + 0x65;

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
  // 抓帧用 DIB / 内存 DC：会话期间复用，避免 30ms / 10ms 一拍反复创建销毁最多
  // 32MiB 的位图与 DC。拼接状态直接借用 cap_bits，不再为每拍复制一份 vector。
  HDC cap_dc = nullptr;
  HBITMAP cap_bmp = nullptr;
  HGDIOBJ cap_old = nullptr;
  void* cap_bits = nullptr;
  int cap_w = 0;
  int cap_h = 0;
  std::vector<uint32_t> thumb;      // 缩略图（tw × trows，0x00RRGGBB）
  int tw = 0;
  int trows = 0;
  int tcap = 0;
  // 每缩略行覆盖的画布行数（3.35.8）：绘制 / 指示框 / 点击 / 拖动四处的**唯一**基准。
  // 画布长出 tcap 行以后翻倍重采样（thumb_reband），保证条身始终能覆盖整张长图。
  int band = 1;
  int quiet = 0;  // 连续无变化 tick 数
  int fast = 0;   // 快档剩余拍数（丢帧 / 滚太快时拉高采样率，见 tick）
  int tick_ms = kTickMs;  // 当前定时器间隔（避免每拍都 SetTimer）
  // 缩略图滚动条（3.35.6）：点击 / 按住拖动条身 / 条身上滚轮 → 驱动页面滚动，把左边
  // 画面带到长图对应行。旧的「双击放大」（loupe）已移除：放大态拖动闪烁、且只是竖向
  // 1:1 的伪放大，看不清（用户反馈）—— 跳转需求由滚动条承担。
  bool view_dragging = false;   // 按住条身拖动中（跟手连续跳转）
  int view_drag_y = 0;          // 拖动起点（客户区 y）
  int view_drag_row = 0;        // 拖动起点对应的画布行
  // 跳转状态机：jump_start 只登记目标并启动 kJumpTimer，jump_tick 每拍合成滚轮事件
  // 驱动页面、靠 st.pos 闭环校正。**不在消息回调里同步等页面滚完** —— 那会卡住 UI
  // 线程，抓帧 tick 一停，页面再怎么滚也拼不上（用户看到「点了没反应然后冻住」）。
  bool jumping = false;
  int jump_target = 0;          // 目标画布行
  int jump_ticks = 0;           // 已发事件拍数（硬上限防失控）
  int jump_stall = 0;           // 连续无变化拍数（页面不吃滚轮即停）
  int jump_last_pos = 0;        // 上一拍的 st.pos
  int jump_dir = 0;             // 当前方向（+1 向下 / -1 向上 / 0 未定）
  int jump_reversals = 0;       // 方向反转次数（过冲震荡守卫）
  // 正在注入合成滚轮（3.35.8）：低级钩子在**同一次 SendInput 里**被同步回调，它会把
  // 「光标恰好在预览条上」的自己发的事件当成用户在条上滚轮而吞掉 —— 那是 3.35.7
  // 「点击预览条完全没反应」的直接成因。标志位之外，dwExtraInfo 也打上标记做冗余。
  bool jump_inject = false;
  Options opt{};
  bool busy = false;  // 输出动作进行中（防连按 / 防定时器与对话框并发抓帧）
  // 暂停抓帧（3.34.0）：冻结画面，让用户去页面调试 / 等加载；恢复后靠 stitch 的
  // 全画布重定位接回原位置（3.33.6），不需要用户滚回原处。
  bool paused = false;
  // 长图标注（3.34.0）：标注存**画布行坐标**（画布只向下增长，继续拼接不会让它错位）。
  gui::annot_math::Doc doc;

  // ── 直接标注（3.35.0）──
  //
  // 不冻结、不开编辑器：标注画在一个**透明标注层**上（点击穿透、排除出抓屏），
  // 左键由低级鼠标钩子在选区内截获，滚轮/键盘照常归页面 —— 这就是「边滚边标」。
  // 只有选中了工具（annot_tool >= 0）才截获左键；指针模式下页面可正常点击。
  int annot_tool = -1;  // -1 = 指针；否则是 am::Tool 的值
  uint32_t annot_color = 0xFFFF3B30;
  int annot_thickness = 3;
  bool annot_active = false;   // 左键按下中（钩子据此决定是否继续投递移动/抬起）
  am::Shape annot_draft;
  POINT annot_origin{};
  ULONGLONG annot_last_post = 0;  // 钩子里节流 mousemove 投递（8ms 一次，画线才跟手）
  HWND anno = nullptr;            // 透明标注层窗口
  HDC anno_dc = nullptr;          // 32bpp PARGB DIB 的兼容 DC（UpdateLayeredWindow 用）
  HBITMAP anno_bmp = nullptr;
  void* anno_bits = nullptr;
  int anno_w = 0;
  int anno_h = 0;
  bool anno_shown = false;  // 只在可见性变化时 ShowWindow（每帧调用会干扰合成）
  // 草稿层（3.35.4）：拖动中的草稿画在**一个只有草稿包围盒那么大的小窗口**上。
  // 主标注层一次上传是整个选区（1920×1080 约 8MB、4K 约 33MB，5~20ms），拖动时每帧
  // 做一次会把 UI 线程占满；而低级鼠标钩子就在同一线程，被饿死后系统等钩子返回 ——
  // 表现就是「按住左键鼠标动不了」。草稿窗口通常几十万像素，上传不到 1ms。
  HWND draft_wnd = nullptr;
  HDC draft_dc = nullptr;
  HBITMAP draft_bmp = nullptr;
  void* draft_bits = nullptr;
  int draft_w = 0;
  int draft_h = 0;
  bool draft_shown = false;
  // 标注层能否排除出抓屏（WDA_EXCLUDEFROMCAPTURE）。失败时不启用直接标注，
  // 否则标注会被下一帧 BitBlt 烧进画布（不可撤销的污染）。
  bool anno_capture_safe = true;
  // 文字标注的输入框（唯一需要输入法焦点的工具：临时抢一次焦点，输完立刻放开）。
  HWND annot_edit = nullptr;
  WNDPROC annot_edit_old = nullptr;
  POINT annot_text_pt{};  // 文字落点的**画布坐标**
  // 操作条 / 预览条几何（绘制与命中共用一份）。
  int bar_w = 0;
  int bar_h = 0;
  int view_w = 0;
  int view_h = 0;
  // 操作条按钮表：**画在哪就能点哪**（与覆盖层 layout_toolbar/hit_toolbar 同一约定）。
  // cmd != 0 是动作（复制/保存/…），cmd == 0 是笔刷项（工具/颜色/线宽），slot 决定图标。
  struct BarItem {
    gui::RectF rect;
    int cmd = 0;
    int slot = -1;
  };
  std::vector<BarItem> bar_items;
  int bar_hover = -1;
  int bar_text_right = 0;  // 状态文字可用的右边界（layout_bar 算，绘制用）
  // 工具条几何（create_windows 算一次，layout_bar 与绘制共用）：
  // 尺寸随屏幕宽度在「30/24 按钮」两档之间切，和覆盖层工具栏同一套参数。
  int bar_btn = 0;
  int bar_gap = 0;
  int bar_pad = 0;
  int bar_sep = 0;
  int bar_color_w = 0;
  int bar_thick_w = 0;
  // 工具条 / 预览条的屏幕矩形（缓存给鼠标钩子用：钩子里不能做 GetWindowRect 这类调用，
  // 但必须知道「这一点是不是点在工具栏上」—— 选区几乎占满屏幕时工具栏会回退到选区内部，
  // 那时不排除就会把点按钮当成画标注）。
  RECT bar_rect{};
  RECT view_rect{};
  // 工具条后备缓冲（3.35.1）：33 个 GDI+ 图标逐条画到窗口 DC 上，鼠标一动就看得见
  // 逐条重绘的闪烁。双缓冲后一次 BitBlt 上屏。
  HDC bar_mem = nullptr;
  HBITMAP bar_mem_bmp = nullptr;
  int bar_mem_w = 0;
  int bar_mem_h = 0;
  // 预览条后备缓冲（3.35.6）：缩略图 + 视口指示框逐件画到窗口 DC 会整屏闪
  // （用户报「双击放大后拖动预览闪烁」的根因之一）。同款双缓冲。
  HDC view_mem = nullptr;
  HBITMAP view_mem_bmp = nullptr;
  int view_mem_w = 0;
  int view_mem_h = 0;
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
void destroy_capture_dib() {
  if (g.cap_dc != nullptr) {
    if (g.cap_bmp != nullptr && g.cap_old != nullptr) ::SelectObject(g.cap_dc, g.cap_old);
    ::DeleteDC(g.cap_dc);
    g.cap_dc = nullptr;
  }
  if (g.cap_bmp != nullptr) {
    ::DeleteObject(g.cap_bmp);
    g.cap_bmp = nullptr;
  }
  g.cap_old = nullptr;
  g.cap_bits = nullptr;
  g.cap_w = 0;
  g.cap_h = 0;
}

bool ensure_capture_dib() {
  if (g.cap_dc != nullptr && g.cap_bmp != nullptr && g.cap_bits != nullptr &&
      g.cap_old != nullptr && g.cap_w == g.w && g.cap_h == g.h) {
    return true;
  }
  destroy_capture_dib();
  BITMAPINFO bi{};
  bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bi.bmiHeader.biWidth = g.w;
  bi.bmiHeader.biHeight = -g.h;  // 自顶向下
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  bi.bmiHeader.biCompression = BI_RGB;
  void* bits = nullptr;
  HDC screen = ::GetDC(nullptr);
  if (screen == nullptr) return false;
  HBITMAP bmp = ::CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
  HDC dc = (bmp != nullptr) ? ::CreateCompatibleDC(screen) : nullptr;
  ::ReleaseDC(nullptr, screen);
  if (bmp == nullptr || bits == nullptr || dc == nullptr) {
    if (dc != nullptr) ::DeleteDC(dc);
    if (bmp != nullptr) ::DeleteObject(bmp);
    return false;
  }
  HGDIOBJ old = ::SelectObject(dc, bmp);
  if (old == nullptr || old == HGDI_ERROR) {
    ::DeleteDC(dc);
    ::DeleteObject(bmp);
    return false;
  }
  g.cap_dc = dc;
  g.cap_bmp = bmp;
  g.cap_old = old;
  g.cap_bits = bits;
  g.cap_w = g.w;
  g.cap_h = g.h;
  return true;
}

bool grab_frame() {
  if (g.w <= 0 || g.h <= 0) return false;
  if (!ensure_capture_dib()) return false;
  HDC scr = ::GetDC(nullptr);
  if (scr == nullptr) return false;
  // 标注层是分层窗口：WDA_EXCLUDEFROMCAPTURE 成功时由系统排除，失败时靠**去掉
  // CAPTUREBLT** 兜底 —— 这个标志正是「把分层窗口也画进来」的开关，去掉它标注层
  // 就不会入镜。只在确实有标注时去掉，平时仍然保留（Discord 覆盖层等要靠它才抓得到）。
  const bool has_annot = !g.doc.empty() || g.annot_active;
  const DWORD rop = (has_annot && !g.anno_capture_safe) ? SRCCOPY : (SRCCOPY | CAPTUREBLT);
  const BOOL blt = ::BitBlt(g.cap_dc, 0, 0, g.w, g.h, scr, g.sel.left, g.sel.top, rop);
  ::ReleaseDC(nullptr, scr);
  if (!blt) return false;
  return true;
}

// ── 缩略图 ──
// 每缩略行取所覆盖画布行的 RGB 平均（sniplite thumb_update 同款）。每行覆盖多少画布
// 行由 g.band 决定，与 draw_view / row_at_view_y 共用同一份基准（3.35.8）。
void thumb_update() {
  const int w = g.w;
  const int tw = g.tw;
  if (tw <= 0 || w <= 0) return;
  const int row_span = std::max(g.band, 1);
  for (; g.trows < g.tcap && static_cast<long long>(g.trows + 1) * row_span <= g.st.rows;
       ++g.trows) {
    const int y0 = g.trows * row_span;
    const int y1 = std::min((g.trows + 1) * row_span, g.st.rows);
    uint32_t* d = g.thumb.data() + static_cast<std::size_t>(g.trows) * tw;
    for (int x = 0; x < tw; ++x) {
      const int xa = std::min(x * w / tw, w - 1);
      const int xb = std::min((x + 1) * w / tw, w);
      unsigned long long r = 0, gg = 0, b = 0, n = 0;
      for (int y = y0; y < y1; ++y) {
        const uint32_t* p = g.st.canvas.row_data(y);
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

// 缩略图重采样（3.35.8）：画布长过「tcap × band」行之后，把每行覆盖的画布行数翻倍、
// 行数减半。不翻倍的话 trows 被 tcap 卡死不再增长，而指示框 / 点击仍按全量 rows 换算
// —— 长图越往后偏差越大（用户报的「预览图里的区域偏了」）。
// 两行取平均就够：缩略图只管看清内容走向，不需要精确的像素平均。
void thumb_reband(int new_band) {
  if (new_band <= g.band || g.tw <= 0 || g.trows < 2) return;
  const int tw = g.tw;
  const int half = g.trows / 2;  // 向下取整：尾部半行丢掉，由 thumb_update 按新 band 补齐
  for (int j = 0; j < half; ++j) {
    const uint32_t* a = g.thumb.data() + static_cast<std::size_t>(j * 2) * tw;
    const uint32_t* b = g.thumb.data() + static_cast<std::size_t>(j * 2 + 1) * tw;
    uint32_t* d = g.thumb.data() + static_cast<std::size_t>(j) * tw;
    for (int x = 0; x < tw; ++x) {
      const uint32_t v1 = a[x];
      const uint32_t v2 = b[x];
      const uint32_t r = ((v1 >> 16 & 255) + (v2 >> 16 & 255)) / 2;
      const uint32_t gg = ((v1 >> 8 & 255) + (v2 >> 8 & 255)) / 2;
      const uint32_t bb = ((v1 & 255) + (v2 & 255)) / 2;
      d[x] = r << 16 | gg << 8 | bb;
    }
  }
  g.trows = half;
  g.band = new_band;
}

// 画布超出缩略图能表示的范围就翻倍重采样。band 上限 64：tcap × 64 远超 kMaxRows。
void thumb_fit() {
  while (g.band < 64 && g.trows >= g.tcap &&
         static_cast<long long>(g.trows) * g.band < g.st.rows) {
    const int next = g.band * 2;
    thumb_reband(next);
    if (g.band == next) break;
  }
}

// ── 直接标注（3.35.0）──
//
// 结构：选区上盖一个**透明的**标注层窗口（WS_EX_LAYERED + WS_EX_TRANSPARENT，
// 鼠标完全穿透），每次标注变化用 UpdateLayeredWindow 重画；左键由低级鼠标钩子在
// 选区内截获后投递到 frame（钩子只做坐标判断 + PostMessage）。
//
// 为什么标注层必须排除出抓屏：抓帧是 BitBlt 选区，标注层正好盖在选区上 ——
// 不排除的话标注会被「烧」进画布，之后又叠加矢量标注，等于画两遍。
//
// 坐标：屏幕点 → 画布行（st.pos + 相对选区顶部的 y）。画布只向下增长，所以标注
// 一旦落下就永远跟着那段内容走，滚走再从上面滚回来也还是原位。
POINT canvas_point(int sx, int sy) {
  return POINT{sx - g.sel.left, g.st.pos + (sy - g.sel.top)};
}

void destroy_anno_dib() {
  if (g.anno_dc != nullptr) {
    if (g.anno_bmp != nullptr) ::SelectObject(g.anno_dc, nullptr);
    ::DeleteDC(g.anno_dc);
    g.anno_dc = nullptr;
  }
  if (g.anno_bmp != nullptr) {
    ::DeleteObject(g.anno_bmp);
    g.anno_bmp = nullptr;
  }
  g.anno_bits = nullptr;
  g.anno_w = 0;
  g.anno_h = 0;
}

bool ensure_anno_dib() {
  if (g.anno_dc != nullptr && g.anno_w == g.w && g.anno_h == g.h) return true;
  destroy_anno_dib();
  BITMAPINFO bi{};
  bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bi.bmiHeader.biWidth = g.w;
  bi.bmiHeader.biHeight = -g.h;  // 自顶向下（与抓帧 DIB / draw_shape 的坐标一致）
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  bi.bmiHeader.biCompression = BI_RGB;
  void* bits = nullptr;
  HDC screen = ::GetDC(nullptr);
  const HBITMAP bmp = ::CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
  ::ReleaseDC(nullptr, screen);
  if (bmp == nullptr) return false;
  const HDC dc = ::CreateCompatibleDC(nullptr);
  if (dc == nullptr) {
    ::DeleteObject(bmp);
    return false;
  }
  ::SelectObject(dc, bmp);
  g.anno_dc = dc;
  g.anno_bmp = bmp;
  g.anno_bits = bits;
  g.anno_w = g.w;
  g.anno_h = g.h;
  return true;
}

// 重画标注层。没有标注时直接隐藏窗口（零开销）。
void redraw_annot() {
  if (g.anno == nullptr || !::IsWindow(g.anno)) return;
  // 拖动中的草稿不在这里画 —— 见 draft_wnd（整窗上传会把 UI 线程占满，钩子被饿死）。
  // 3.35.8：**lost 不再整体隐藏标注**。lost 时 pos 冻结在上一次定位值，标注按它画
  // 至少「留在原处」；整体消失会让用户以为标注丢了（他刚画完、滚一下就不见了）。
  if (g.doc.empty() || g.st.rows <= 0) {
    if (g.anno_shown) {
      ::ShowWindow(g.anno, SW_HIDE);
      g.anno_shown = false;
    }
    return;
  }
  if (!ensure_anno_dib()) return;
  std::memset(g.anno_bits, 0,
              static_cast<std::size_t>(g.anno_w) * static_cast<std::size_t>(g.anno_h) * 4u);
  {
    Gdiplus::Bitmap bmp(g.anno_w, g.anno_h, g.anno_w * 4, PixelFormat32bppPARGB,
                        static_cast<BYTE*>(g.anno_bits));
    if (bmp.GetLastStatus() != Gdiplus::Ok) return;
    Gdiplus::Graphics gfx(&bmp);
    gfx.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    gfx.SetCompositingMode(Gdiplus::CompositingModeSourceOver);
    // 标注坐标是画布行，屏幕行 = 画布行 - pos。
    gfx.TranslateTransform(0.0f, -static_cast<float>(g.st.pos));

    screenshot::RenderContext rc;
    // 当前帧借用会话 DIB 的像素，直到下一次 BitBlt 前都有效。
    rc.desktop = reinterpret_cast<const uint8_t*>(screenshot::stitch::last_frame_data(g.st));
    rc.desktop_pitch = g.w * 4;
    rc.vx = 0;
    rc.vy = -g.st.pos;  // 取样点 = 画布坐标 + (vx,vy) = 屏幕坐标，正好落在当前帧上
    rc.vw = g.w;
    rc.vh = g.h;
    rc.dpi = 96;

    const int top = g.st.pos;
    const int bottom = g.st.pos + g.h;
    for (const am::Shape& s : g.doc.shapes()) {
      // 视口外的标注不画：马赛克 / 放大标注还会从 st.last_frame 取样，越界只能取到黑。
      if (s.rect.y >= bottom || s.rect.bottom() <= top) continue;
      screenshot::draw_shape(&gfx, rc, s, false);
    }
  }

  POINT dst{g.sel.left, g.sel.top};
  POINT src{0, 0};
  SIZE size{g.anno_w, g.anno_h};
  BLENDFUNCTION bf{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
  HDC screen = ::GetDC(nullptr);
  ::UpdateLayeredWindow(g.anno, screen, &dst, &size, g.anno_dc, &src, 0, &bf, ULW_ALPHA);
  ::ReleaseDC(nullptr, screen);
  if (!g.anno_shown) {
    ::ShowWindow(g.anno, SW_SHOWNOACTIVATE);
    g.anno_shown = true;
  }
}

void destroy_draft_dib() {
  if (g.draft_dc != nullptr) {
    if (g.draft_bmp != nullptr) ::SelectObject(g.draft_dc, nullptr);
    ::DeleteDC(g.draft_dc);
    g.draft_dc = nullptr;
  }
  if (g.draft_bmp != nullptr) {
    ::DeleteObject(g.draft_bmp);
    g.draft_bmp = nullptr;
  }
  g.draft_bits = nullptr;
  g.draft_w = 0;
  g.draft_h = 0;
}

bool ensure_draft_dib(int w, int h) {
  if (g.draft_dc != nullptr && g.draft_w == w && g.draft_h == h) return true;
  destroy_draft_dib();
  BITMAPINFO bi{};
  bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bi.bmiHeader.biWidth = w;
  bi.bmiHeader.biHeight = -h;
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  bi.bmiHeader.biCompression = BI_RGB;
  void* bits = nullptr;
  HDC screen = ::GetDC(nullptr);
  const HBITMAP bmp = ::CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
  ::ReleaseDC(nullptr, screen);
  if (bmp == nullptr) return false;
  const HDC dc = ::CreateCompatibleDC(nullptr);
  if (dc == nullptr) {
    ::DeleteObject(bmp);
    return false;
  }
  ::SelectObject(dc, bmp);
  g.draft_dc = dc;
  g.draft_bmp = bmp;
  g.draft_bits = bits;
  g.draft_w = w;
  g.draft_h = h;
  return true;
}

void hide_draft() {
  if (g.draft_wnd != nullptr && g.draft_shown) {
    ::ShowWindow(g.draft_wnd, SW_HIDE);
    g.draft_shown = false;
  }
}

// 只画「拖动中的草稿」，窗口大小 = 草稿包围盒（+8px 留给线宽和箭头）。
// 这是拖动期间唯一的重绘，通常几十万像素，上传不到 1ms —— UI 线程留得住，
// 同线程的低级鼠标钩子才不会被饿死（否则就是「按住左键鼠标动不了」）。
void redraw_draft() {
  if (g.draft_wnd == nullptr || !::IsWindow(g.draft_wnd)) return;
  if (!g.annot_active) {
    hide_draft();
    return;
  }
  const am::RectI& r = g.annot_draft.rect;
  const int top = g.st.pos;
  // 画布坐标 → 选区局部坐标（y - top），再夹进选区。
  const int x0 = std::max(r.x - 8, 0);
  const int y0 = std::max(r.y - top - 8, 0);
  const int x1 = std::min(r.right() + 8, g.w);
  const int y1 = std::min(r.bottom() - top + 8, g.h);
  const int w = x1 - x0;
  const int h = y1 - y0;
  if (w < 2 || h < 2) {
    hide_draft();
    return;
  }
  if (!ensure_draft_dib(w, h)) return;
  std::memset(g.draft_bits, 0,
              static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u);
  {
    Gdiplus::Bitmap bmp(w, h, w * 4, PixelFormat32bppPARGB,
                        static_cast<BYTE*>(g.draft_bits));
    if (bmp.GetLastStatus() != Gdiplus::Ok) return;
    Gdiplus::Graphics gfx(&bmp);
    gfx.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    gfx.SetCompositingMode(Gdiplus::CompositingModeSourceOver);
    // 草稿存的是画布坐标：平移到窗口局部（-x0, -(y0 + top)）。
    gfx.TranslateTransform(-static_cast<float>(x0), -static_cast<float>(y0 + top));
    screenshot::RenderContext rc;
    rc.desktop = reinterpret_cast<const uint8_t*>(screenshot::stitch::last_frame_data(g.st));
    rc.desktop_pitch = g.w * 4;
    rc.vx = 0;
    rc.vy = -top;  // 取样点 = 画布坐标 + (0,-top) = 选区局部
    rc.vw = g.w;
    rc.vh = g.h;
    rc.dpi = 96;
    screenshot::draw_shape(&gfx, rc, g.annot_draft, am::draft_needs_outline(g.annot_draft.tool));
  }
  POINT dst{g.sel.left + x0, g.sel.top + y0};
  POINT src{0, 0};
  SIZE size{w, h};
  BLENDFUNCTION bf{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
  HDC screen = ::GetDC(nullptr);
  ::UpdateLayeredWindow(g.draft_wnd, screen, &dst, &size, g.draft_dc, &src, 0, &bf, ULW_ALPHA);
  ::ReleaseDC(nullptr, screen);
  if (!g.draft_shown) {
    ::ShowWindow(g.draft_wnd, SW_SHOWNOACTIVATE);
    g.draft_shown = true;
  }
}

void commit_annot() {
  const bool too_small =
      !am::is_track_tool(g.annot_draft.tool) &&
      (g.annot_draft.rect.w < 2 || g.annot_draft.rect.h < 2);
  if (!too_small && !g.annot_draft.rect.empty()) g.doc.add(g.annot_draft);
  g.annot_draft = am::Shape{};
}

// 文字标注：唯一必须走输入法的工具，所以是唯一「临时抢焦点」的地方。
// 用**顶层** EDIT 而不是会话窗口的子控件 —— 会话窗口的 region 把选区挖空了，
// 落在里面的子窗口会被裁剪（曾经把边框画在镂空区就是这样什么都看不到）。
void commit_annot_text(bool keep) {
  if (g.annot_edit == nullptr) return;
  wchar_t buf[512] = {0};
  const int len = ::GetWindowTextW(g.annot_edit, buf,
                                   static_cast<int>(sizeof(buf) / sizeof(buf[0])));
  const HWND edit = g.annot_edit;
  g.annot_edit = nullptr;  // 先清：WM_KILLFOCUS 会再进来一次
  ::DestroyWindow(edit);
  g.annot_edit_old = nullptr;
  if (keep && len > 0) {
    am::Shape s;
    s.tool = am::Tool::Text;
    s.text.assign(buf, static_cast<std::size_t>(len));
    s.argb = g.annot_color;
    s.thickness = g.annot_thickness;
    s.rect.x = g.annot_text_pt.x;
    s.rect.y = g.annot_text_pt.y;
    s.rect.h = static_cast<int>(std::lround(scaled(22)));
    s.rect.w = static_cast<int>(std::lround(measure_text(to_utf8(s.text), 2) + scaled(4)));
    g.doc.add(s);
  }
  g.annot_active = false;
  redraw_annot();
  invalidate_bar();
}

LRESULT CALLBACK annot_edit_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
  if (m == WM_KEYDOWN) {
    if (w == VK_RETURN) {
      commit_annot_text(true);
      return 0;
    }
    if (w == VK_ESCAPE) {
      commit_annot_text(false);
      return 0;
    }
  }
  if (m == WM_KILLFOCUS) {
    commit_annot_text(true);
    return 0;
  }
  if (g.annot_edit_old != nullptr) return ::CallWindowProcW(g.annot_edit_old, h, m, w, l);
  return ::DefWindowProcW(h, m, w, l);
}

void begin_annot_text(POINT canvas_pt) {
  g.annot_text_pt = canvas_pt;
  const int sx = g.sel.left + canvas_pt.x;
  const int sy = g.sel.top + (canvas_pt.y - g.st.pos);
  g.annot_edit = ::CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST, L"EDIT", L"",
                                   WS_POPUP | WS_BORDER | ES_LEFT | ES_AUTOHSCROLL, sx, sy,
                                   scaled(240), scaled(26), nullptr, nullptr,
                                   ::GetModuleHandleW(nullptr), nullptr);
  if (g.annot_edit == nullptr) return;
  ::SendMessageW(g.annot_edit, WM_SETFONT,
                 reinterpret_cast<WPARAM>(::GetStockObject(DEFAULT_GUI_FONT)), TRUE);
  g.annot_edit_old = reinterpret_cast<WNDPROC>(
      ::SetWindowLongPtrW(g.annot_edit, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(annot_edit_proc)));
  ::ShowWindow(g.annot_edit, SW_SHOW);
  // 抢焦点：用户刚在选区上点了一下（属于「刚收到输入事件」的进程），前台锁允许。
  ::SetForegroundWindow(g.annot_edit);
  ::SetFocus(g.annot_edit);
}

void annot_down(int sx, int sy) {
  // lost 只表示当前页面帧暂时无法更新，画布中已经拼好的内容和标注仍然可编辑。
  // 这里拒绝输入会让文字工具和所有图形工具在一次丢帧后永久失效。
  if (!g.on || g.busy || g.st.rows <= 0 || g.annot_tool < 0) {
    g.annot_active = false;
    return;
  }
  const POINT pt = canvas_point(sx, sy);
  debug_log::append(L"screenshot.log",
                    "scroll annot down tool=" + std::to_string(g.annot_tool) +
                        " pt=" + std::to_string(pt.x) + "," + std::to_string(pt.y) +
                        " anno=" + std::string(g.anno != nullptr ? "1" : "0"));
  g.annot_active = true;
  g.annot_origin = pt;
  g.annot_draft = am::Shape{};
  g.annot_draft.tool = static_cast<am::Tool>(g.annot_tool);
  g.annot_draft.argb = g.annot_color;
  g.annot_draft.thickness = g.annot_thickness;
  g.annot_draft.pts.push_back(am::PointI{pt.x, pt.y});
  if (am::is_two_point_tool(g.annot_draft.tool)) g.annot_draft.pts.push_back(am::PointI{pt.x, pt.y});
  g.annot_draft.rect = am::RectI{pt.x, pt.y, 1, 1};

  if (g.annot_draft.tool == am::Tool::Number) {
    const int size = scaled(8 + g.annot_thickness * 4);
    am::Shape s;
    s.tool = am::Tool::Number;
    s.rect = am::RectI{pt.x - size / 2, pt.y - size / 2, size, size};
    s.argb = g.annot_color;
    s.thickness = g.annot_thickness;
    s.number = am::next_number(g.doc.shapes());
    g.doc.add(s);
    g.annot_active = false;
    g.annot_draft = am::Shape{};
    redraw_annot();
    return;
  } else if (am::is_text_tool(g.annot_draft.tool)) {
    g.annot_active = false;
    g.annot_draft = am::Shape{};
    begin_annot_text(POINT{pt.x, pt.y});
    return;
  }
  redraw_draft();
}

void annot_move(int sx, int sy) {
  if (!g.annot_active) return;
  if (g.busy) {
    g.annot_active = false;
    g.annot_draft = am::Shape{};
    hide_draft();
    return;
  }
  const POINT pt = canvas_point(sx, sy);
  if (am::is_drag_tool(g.annot_draft.tool)) {
    g.annot_draft.pts.push_back(am::PointI{pt.x, pt.y});
    g.annot_draft.rect = am::shape_bounds(g.annot_draft);
  } else if (am::is_two_point_tool(g.annot_draft.tool)) {
    g.annot_draft.pts.resize(2);
    g.annot_draft.pts[1] = am::PointI{pt.x, pt.y};
    g.annot_draft.rect = am::shape_bounds(g.annot_draft);
  } else {
    g.annot_draft.rect = am::clamp_to_selection(
        sm::normalize(sm::PointI{g.annot_origin.x, g.annot_origin.y},
                      sm::PointI{pt.x, pt.y}),
        sm::RectI{0, 0, g.w, g.st.rows});
  }
  redraw_draft();
}

void annot_up(int sx, int sy) {
  if (!g.annot_active) return;
  if (g.busy) {
    g.annot_active = false;
    g.annot_draft = am::Shape{};
    hide_draft();
    return;
  }
  const POINT pt = canvas_point(sx, sy);
  if (am::is_drag_tool(g.annot_draft.tool)) {
    g.annot_draft.pts.push_back(am::PointI{pt.x, pt.y});
    g.annot_draft.rect = am::shape_bounds(g.annot_draft);
  } else if (am::is_two_point_tool(g.annot_draft.tool)) {
    g.annot_draft.pts.resize(2);
    g.annot_draft.pts[1] = am::PointI{pt.x, pt.y};
    g.annot_draft.rect = am::shape_bounds(g.annot_draft);
  } else {
    g.annot_draft.rect = am::clamp_to_selection(
        sm::normalize(sm::PointI{g.annot_origin.x, g.annot_origin.y},
                      sm::PointI{pt.x, pt.y}),
        sm::RectI{0, 0, g.w, g.st.rows});
  }
  g.annot_active = false;
  commit_annot();
  hide_draft();
  redraw_annot();
}

void reset_annot_tool() {
  g.annot_tool = -1;
  g.annot_active = false;
  redraw_annot();
}

void set_annot_tool(int tool) {
  // 只有「标注层根本不存在」才拒绝（那种情况画了也没处显示）。WDA 排除抓屏失败不算：
  // 抓帧那边有「有标注时去掉 CAPTUREBLT」的兜底，功能照样可用。
  if (tool >= 0 && g.anno == nullptr) {
    gui::toast_queue().push("标注层未创建，就地标注不可用", Tone::Danger);
    g.annot_tool = -1;
    return;
  }
  g.annot_tool = tool;
  g.annot_active = false;
  debug_log::append(L"screenshot.log", "scroll annot tool=" + std::to_string(tool));
  redraw_annot();
}

// ── tick ──
void tick() {
  // 暂停 / 输出进行中不抓帧。定时器照跑（一次判断的代价远小于 KillTimer/SetTimer
  // 成对维护「当前间隔」的状态机，恢复时也不会漏设快/慢档）。
  if (g.paused || g.busy) return;
  // 兜底：工具被切走（比如点了指针）后 annot_active 不该还挂着，
  // 否则这一帧之后会话再也不会恢复抓帧。
  if (g.annot_active && g.annot_tool < 0) g.annot_active = false;
  // 正在拖动画标注：**冻结抓帧**。草稿坐标是「画布行」，屏幕位置 = 画布行 - pos；
  // 页面还有惯性滚动时 pos 一直在变，矩形就会跟着内容反向漂 —— 用户看到的是
  // 「鼠标反着来、拉不动」。拖这一两秒本来也滚不了页面，停抓帧零代价。
  if (g.annot_active) return;
  if (!grab_frame()) return;
  const int rows_before = g.st.rows;
  const int pos_before = g.st.pos;
  const bool lost_before = g.st.lost;
  // 借用常驻 DIB 的像素，省掉每拍把整帧复制到 vector 的成本。
  const bool changed = screenshot::stitch::stitch_frame_borrowed(
      g.st, static_cast<const uint32_t*>(g.cap_bits));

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
    // 画布回滚（页脚扣留）时缩略图也要跟着收缩：否则缩略图尾部留着已经被回滚掉的内容，
    // 之后重新拼进来的那段不再重画，长图末尾就多出一截旧内容（3.35.8）。
    if (g.st.rows < rows_before) {
      g.trows = std::min(g.trows, g.st.rows / std::max(g.band, 1));
    }
    thumb_fit();  // 画布超出缩略图覆盖范围时先翻倍重采样，否则长图后段在条上无处安放
    thumb_update();
    invalidate_bar();
    invalidate_view();
  } else if (g.quiet < kQuietLimit) {
    ++g.quiet;
  }
  // 标注贴在画布内容上：pos 变（页面滚了）或 rows 变（页脚扣留回滚 / 继续追加）都要
  // 跟着重画，否则标注会「浮」在原处、或指向已被回滚掉的那段内容（3.35.8）。
  if (!g.doc.empty() && (g.st.pos != pos_before || g.st.rows != rows_before)) redraw_annot();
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
void release_pixel_buffers() {
  screenshot::stitch::free_all(g.st);
  destroy_capture_dib();
  // 会话已结束：最新帧视图随 free_all 清空，DIB 与缩略图一并归还。
  std::vector<uint32_t>().swap(g.thumb);
}

void finish_session() {
  if (g.frame != nullptr && ::IsWindow(g.frame)) ::DestroyWindow(g.frame);
}

// 最终长图的行数（画布 + 被扣住的页脚），不分配整图。用于另存为前预检、
// 避免模态对话框打开期间一直持有最多 160MB 的最终图像。
bool final_image_rows(int* out_rows) {
  const int w = g.w;
  if (w <= 0 || g.st.rows <= 0 || g.st.canvas.empty()) return false;
  const int rows = screenshot::stitch::output_rows(g.st);
  if (out_rows != nullptr) *out_rows = rows;
  return true;
}

// 画布 + 被扣住的页脚 = 用户看到的最终长图（stitch_finish 的只读版本）。
bool build_final_image(std::vector<uint32_t>& out, int* out_rows) {
  int rows = 0;
  if (!final_image_rows(&rows)) return false;
  const int w = g.w;
  const std::size_t pitch = static_cast<std::size_t>(w);
  const std::size_t total = pitch * static_cast<std::size_t>(rows);
  // reserve + insert 直接写入，不经过 resize 的整图清零；append_rows_to 按块搬运。
  out.clear();
  out.reserve(total);
  g.st.canvas.append_rows_to(out, g.st.rows);
  const int extra = rows - g.st.rows;
  if (extra > 0) {
    const int rest = g.st.rows - g.st.pos;
  const uint32_t* tail = screenshot::stitch::last_frame_data(g.st) +
                         pitch * static_cast<std::size_t>(rest);
    out.insert(out.end(), tail, tail + pitch * static_cast<std::size_t>(extra));
  }
  if (out.size() != total) return false;
  if (out_rows != nullptr) *out_rows = rows;
  return true;
}

// 只拼了一帧就算「没内容」：与 begin() 的 32×32 下限同一个口径，输出没有意义。
bool final_image_ready_rows(int* rows) {
  if (!final_image_rows(rows)) return false;
  if (*rows <= g.h) {
    gui::toast_queue().push("长截图内容太少，再滚一点再输出", Tone::Neutral);
    return false;
  }
  return true;
}

bool final_image_ready(std::vector<uint32_t>& img, int* rows) {
  if (!final_image_ready_rows(rows)) return false;
  return build_final_image(img, rows);
}

// 把长图上已做的标注直接合进最终输出（3.34.0）：用户标注过再按复制 / 保存 / 贴图，
// 拿到的就是带标注的图，不必再进一次编辑器。标注坐标就是画布行坐标，pitch 与
// build_final_image 的 w*4 一致；马赛克 / 放大标注从这里取样（desktop = img 自身）。
void compose_annotations(std::vector<uint32_t>& img, int w, int rows,
                         const std::vector<am::Shape>& shapes) {
  if (shapes.empty() || w <= 0 || rows <= 0) return;
  screenshot::RenderContext rc;
  rc.desktop = reinterpret_cast<const uint8_t*>(img.data());
  rc.desktop_pitch = w * 4;
  rc.vx = 0;
  rc.vy = 0;
  rc.vw = w;
  rc.vh = rows;
  rc.dpi = 96;
  screenshot::draw_shapes_on_bgra(img.data(), w, rows, w * 4, rc, shapes);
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
  compose_annotations(img, w, rows, g.doc.shapes());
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
  ::UnregisterHotKey(g.frame, kHotPause);
  for (int i = 0; i < tcfg::kItemCount; ++i) {
    ::UnregisterHotKey(g.frame, static_cast<int>(kHotItemBase) + i);
    ::UnregisterHotKey(g.frame, static_cast<int>(kHotToolFirst) + i);
    if (i < 9) ::UnregisterHotKey(g.frame, static_cast<int>(kHotColorFirst) + i);
  }
  ::UnregisterHotKey(g.frame, static_cast<int>(kHotThickMinus));
  ::UnregisterHotKey(g.frame, static_cast<int>(kHotThickPlus));
}

UINT win_mods(uint8_t m) {
  UINT r = 0;
  if (m & hotkey_math::kModCtrl) r |= MOD_CONTROL;
  if (m & hotkey_math::kModAlt) r |= MOD_ALT;
  if (m & hotkey_math::kModShift) r |= MOD_SHIFT;
  if (m & hotkey_math::kModWin) r |= MOD_WIN;
  return r;
}

// 恢复失败无所谓：按钮仍然可用，且会话很快就结束。
// 3.42.0：工具 / 动作的键位来自可配置 chord（仅注册含修饰键的 —— 裸键会抢占页面打字）；
// 工具另保留 Ctrl+1..9 的位置快捷（按可见顺序），与覆盖层共用同一份配置次序。
void register_hotkeys_soft() {
  if (g.frame == nullptr || !::IsWindow(g.frame)) return;
  ::RegisterHotKey(g.frame, kHotCopy, 0, VK_RETURN);
  ::RegisterHotKey(g.frame, kHotCancel, 0, VK_ESCAPE);
  ::RegisterHotKey(g.frame, kHotPause, MOD_NOREPEAT, 'P');
  // 配置项的可配 chord（工具 + 动作），仅含修饰键者。
  for (int i = 0; i < tcfg::kItemCount; ++i) {
    const tcfg::ItemId id = static_cast<tcfg::ItemId>(i);
    if (!tcfg::is_applicable(id, tcfg::BarScope::Scroll)) continue;
    const int idx = tcfg::index_of(g.opt.toolbar, id);
    if (idx < 0) continue;
    const tcfg::Item& it = g.opt.toolbar.items[static_cast<std::size_t>(idx)];
    if (!it.visible || !it.shortcut.set() || it.shortcut.mods == 0) continue;
    ::RegisterHotKey(g.frame, static_cast<int>(kHotItemBase) + i,
                     win_mods(it.shortcut.mods), static_cast<UINT>(it.shortcut.vk));
  }
  // 工具的位置快捷键 Ctrl+1..9（前 9 个可见工具项，按视觉次序）。
  int ti = 0;
  for (const tcfg::Item& it : g.opt.toolbar.items) {
    if (!bar_item_shown(it)) continue;
    if (it.id == tcfg::ItemId::Pointer || item_tool_index(it.id) >= 0) {
      if (ti < 9) {
        ::RegisterHotKey(g.frame, static_cast<int>(kHotToolFirst) + ti, MOD_CONTROL,
                         static_cast<UINT>('1' + ti));
      }
      ++ti;
    }
  }
  for (int i = 0; i < 9; ++i) {
    ::RegisterHotKey(g.frame, static_cast<int>(kHotColorFirst) + i, MOD_SHIFT,
                     static_cast<UINT>('1' + i));
  }
  ::RegisterHotKey(g.frame, static_cast<int>(kHotThickMinus), MOD_CONTROL, VK_OEM_4);
  ::RegisterHotKey(g.frame, static_cast<int>(kHotThickPlus), MOD_CONTROL, VK_OEM_6);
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
  int rows = 0;
  if (!final_image_ready_rows(&rows)) return;
  const int w = g.w;
  // 标注快照在对话框前取好：模态期间焦点切换可能提交文字编辑 / 队列里可能残留输入，
  // 保存图必须与用户按下「另存为」那一刻看到的内容一致（旧实现先合成也是这个结果）。
  const std::vector<am::Shape> shapes = g.doc.shapes();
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
      // 对话框返回后才合成整图：模态等待期间不再把最多 160MB 的最终图抱在手里。
      // ModalPause 已停抓帧，画布不会变；标注用上面取好的快照。
      std::vector<uint32_t> img;
      if (build_final_image(img, &rows)) {
        compose_annotations(img, w, rows, shapes);
        saved = screenshot::image_io::save_bgra(path, img.data(), w, rows, w * 4, g.opt.format,
                                                g.opt.jpeg_quality, error);
      } else {
        error = "长图为空";
      }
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
  compose_annotations(img, w, rows, g.doc.shapes());
  const POINT at{g.sel.left, g.sel.top};  // 贴图落在选区原位（finish_session 之后 g.sel 还在，但不依赖它）
  gui::pin_window::Options po;
  po.topmost = g.opt.pin_top;
  po.show_border = g.opt.pin_border;
  // 顺序与覆盖层 finish_pin 同理：**先**收起会话窗口再建贴图 —— 会话窗口是 TOPMOST，
  // 它销毁时的激活变化会把先建好的贴图压到下面。
  finish_session();
  std::string error;
  if (!gui::pin_window::show_pin_owned(std::move(img), w, rows, at, po, error)) {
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

const char* bar_cmd_name(int cmd) {
  switch (cmd) {
    case kCmdCopy:
      return "复制";
    case kCmdSaveAs:
      return "另存为";
    case kCmdPin:
      return "贴图";
    case kCmdUndo:
      return "撤销";
    case kCmdRedo:
      return "重做";
    case kCmdClear:
      return "清空标注";
    case kCmdClose:
      return "关闭";
    default:
      return "";
  }
}

// 动作项的键位。**必须与 WM_HOTKEY 那张表逐条一致**（改一处等于改两处）。
// 笔刷项（工具 / 颜色 / 线宽）没有全局键位 —— 会话里的键位全留给页面滚动与输出。
// 动作项的键位（3.42.0）：来自可配置 chord；关闭仍是固定 Esc。
std::string bar_cmd_key(int cmd) {
  const tcfg::ItemId id = item_of_barcmd(cmd);
  if (id == tcfg::ItemId::Count) return std::string();
  if (id == tcfg::ItemId::Close) return "Esc";
  const int idx = tcfg::index_of(g.opt.toolbar, id);
  if (idx < 0) return std::string();
  return tcfg::chord_label(g.opt.toolbar.items[static_cast<std::size_t>(idx)].shortcut);
}

// 一个工具条项的名称（hover 时显示在左侧状态文字处，替代「已拼接 N 行」）。
std::string bar_item_name(const Session::BarItem& item) {
  if (item.cmd != kCmdNone) return bar_cmd_name(item.cmd);
  if (item.slot == kOverlaySlotPointer) return "指针（左键还给页面）";
  if (item.slot >= kOverlaySlotToolFirst && item.slot < kOverlaySlotToolFirst + am::kToolCount) {
    return am::tool_label(static_cast<am::Tool>(item.slot - kOverlaySlotToolFirst));
  }
  if (item.slot >= kOverlaySlotColorFirst &&
      item.slot < kOverlaySlotColorFirst + kOverlaySlotColorCount) {
    return "标注颜色";
  }
  if (item.slot >= kOverlaySlotThicknessFirst &&
      item.slot < kOverlaySlotThicknessFirst + kOverlaySlotThicknessCount) {
    return "线宽";
  }
  return "";
}

// 工具条几何参数。与覆盖层 layout_toolbar 同一套数值（30 按钮 / 8 内边距 / 2 间距 /
// 9 分隔 / 20 色块 / 24 线宽），窄屏整体缩到 24/6/1/7/16/20 一档 —— 两处视觉必须一致，
// 否则「普通截图点得准、长截图点不准」这种差异用户只会归因于「长截图有毛病」。
// ── 配置项 ↔ 工具条格子（3.42.0）──
int item_tool_index(tcfg::ItemId id) {
  const int v = static_cast<int>(id);
  if (v >= static_cast<int>(tcfg::ItemId::Rect) && v <= static_cast<int>(tcfg::ItemId::Lens)) {
    return v - 1;
  }
  return -1;
}
int item_slot(tcfg::ItemId id) {
  switch (id) {
    case tcfg::ItemId::Pointer:
      return kOverlaySlotPointer;
    case tcfg::ItemId::Undo:
      return kOverlaySlotUndo;
    case tcfg::ItemId::Redo:
      return kOverlaySlotRedo;
    case tcfg::ItemId::Clear:
      return kOverlaySlotClear;
    case tcfg::ItemId::Close:
      return kOverlaySlotClose;
    case tcfg::ItemId::Save:
      return kOverlaySlotSave;
    case tcfg::ItemId::Pin:
      return kOverlaySlotPin;
    case tcfg::ItemId::Copy:
      return kOverlaySlotCopy;
    default:
      break;
  }
  const int t = item_tool_index(id);
  return t >= 0 ? kOverlaySlotToolFirst + t : -1;
}
int item_category(tcfg::ItemId id) {
  if (id == tcfg::ItemId::Colors) return 1;
  if (id == tcfg::ItemId::Thickness) return 2;
  switch (id) {
    case tcfg::ItemId::Undo:
    case tcfg::ItemId::Redo:
    case tcfg::ItemId::Clear:
    case tcfg::ItemId::Close:
    case tcfg::ItemId::Save:
    case tcfg::ItemId::Pin:
    case tcfg::ItemId::Copy:
      return 3;
    default:
      return 0;
  }
}
bool bar_item_shown(const tcfg::Item& it) {
  return it.visible && tcfg::is_applicable(it.id, tcfg::BarScope::Scroll);
}
int barcmd_of_item(tcfg::ItemId id) {
  switch (id) {
    case tcfg::ItemId::Copy:
      return kCmdCopy;
    case tcfg::ItemId::Save:
      return kCmdSaveAs;
    case tcfg::ItemId::Pin:
      return kCmdPin;
    case tcfg::ItemId::Undo:
      return kCmdUndo;
    case tcfg::ItemId::Redo:
      return kCmdRedo;
    case tcfg::ItemId::Clear:
      return kCmdClear;
    case tcfg::ItemId::Close:
      return kCmdClose;
    default:
      return kCmdNone;
  }
}
tcfg::ItemId item_of_barcmd(int cmd) {
  switch (cmd) {
    case kCmdCopy:
      return tcfg::ItemId::Copy;
    case kCmdSaveAs:
      return tcfg::ItemId::Save;
    case kCmdPin:
      return tcfg::ItemId::Pin;
    case kCmdUndo:
      return tcfg::ItemId::Undo;
    case kCmdRedo:
      return tcfg::ItemId::Redo;
    case kCmdClear:
      return tcfg::ItemId::Clear;
    case kCmdClose:
      return tcfg::ItemId::Close;
    default:
      return tcfg::ItemId::Count;
  }
}

struct BarMetrics {
  int btn = 0;
  int gap = 0;
  int pad = 0;
  int sep = 0;
  int color_w = 0;
  int thick_w = 0;
  int content_w = 0;
};

// 内容宽按**实际可见的配置项**累加（3.42.0），不再写死 19 个按钮。测量与 layout_bar 的
// 填格子逐段同构 —— 两处一旦分叉，卡片宽度就会与内容对不上（最后一个按钮露到卡片外）。
BarMetrics bar_metrics(int max_content_w) {
  BarMetrics m;
  auto calc = [&m](int btn, int gap, int pad, int sep, int color_w, int thick_w) {
    m.btn = btn;
    m.gap = gap;
    m.pad = pad;
    m.sep = sep;
    m.color_w = color_w;
    m.thick_w = thick_w;
    int x = pad;
    int prev = -1;
    for (const tcfg::Item& it : g.opt.toolbar.items) {
      if (!bar_item_shown(it)) continue;
      const int cat = item_category(it.id);
      if (prev != -1 && cat != prev) x += sep - gap;
      prev = cat;
      if (it.id == tcfg::ItemId::Colors) {
        x += kOverlaySlotColorCount * (color_w + gap);
      } else if (it.id == tcfg::ItemId::Thickness) {
        x += kOverlaySlotThicknessCount * (thick_w + gap);
      } else {
        x += btn + gap;
      }
    }
    m.content_w = x + pad - gap;
  };
  calc(scaled(30), scaled(2), scaled(8), scaled(9), scaled(20), scaled(24));
  if (m.content_w > max_content_w) {
    calc(scaled(24), scaled(1), scaled(6), scaled(7), scaled(16), scaled(20));
  }
  return m;
}

// 工具条布局：从右往左填，次序 / 显隐来自 g.opt.toolbar（3.42.0）。
// 画与命中都只认这一份表 —— 「画在哪就能点哪」，别在两处各算一遍几何。
void layout_bar() {
  g.bar_items.clear();
  const int bh = g.bar_btn;
  if (bh <= 0) return;
  const int by = (g.bar_h - bh) / 2;
  int x = g.bar_w - g.bar_pad;
  auto add = [&](int cmd, int slot, int w) {
    x -= w;
    g.bar_items.push_back(
        {gui::RectF(static_cast<float>(x), static_cast<float>(by), static_cast<float>(w),
                    static_cast<float>(bh)),
         cmd, slot});
    x -= g.bar_gap;
  };

  int prev = -1;
  const int n = static_cast<int>(g.opt.toolbar.items.size());
  for (int idx = n - 1; idx >= 0; --idx) {
    const tcfg::Item& it = g.opt.toolbar.items[static_cast<std::size_t>(idx)];
    if (!bar_item_shown(it)) continue;
    const int cat = item_category(it.id);
    if (prev != -1 && cat != prev) x -= g.bar_sep - g.bar_gap;
    prev = cat;
    if (it.id == tcfg::ItemId::Colors) {
      for (int i = kOverlaySlotColorCount - 1; i >= 0; --i) {
        add(kCmdNone, kOverlaySlotColorFirst + i, g.bar_color_w);
      }
    } else if (it.id == tcfg::ItemId::Thickness) {
      for (int i = kOverlaySlotThicknessCount - 1; i >= 0; --i) {
        add(kCmdNone, kOverlaySlotThicknessFirst + i, g.bar_thick_w);
      }
    } else {
      const int slot = item_slot(it.id);
      const int cmd = barcmd_of_item(it.id);
      if (slot >= 0) add(cmd, slot, g.bar_btn);
    }
  }
  g.bar_text_right = x - scaled(6);  // 状态文字可用的右边界
}

void destroy_bar_mem() {
  if (g.bar_mem != nullptr) {
    if (g.bar_mem_bmp != nullptr) ::SelectObject(g.bar_mem, nullptr);
    ::DeleteDC(g.bar_mem);
    g.bar_mem = nullptr;
  }
  if (g.bar_mem_bmp != nullptr) {
    ::DeleteObject(g.bar_mem_bmp);
    g.bar_mem_bmp = nullptr;
  }
  g.bar_mem_w = 0;
  g.bar_mem_h = 0;
}

bool ensure_bar_mem(int w, int h) {
  if (g.bar_mem != nullptr && g.bar_mem_w == w && g.bar_mem_h == h) return true;
  destroy_bar_mem();
  HDC screen = ::GetDC(nullptr);
  g.bar_mem = ::CreateCompatibleDC(screen);
  g.bar_mem_bmp = ::CreateCompatibleBitmap(screen, w, h);
  ::ReleaseDC(nullptr, screen);
  if (g.bar_mem == nullptr || g.bar_mem_bmp == nullptr) {
    destroy_bar_mem();
    return false;
  }
  ::SelectObject(g.bar_mem, g.bar_mem_bmp);
  g.bar_mem_w = w;
  g.bar_mem_h = h;
  return true;
}

void draw_bar(HDC dc) {
  const int bw = g.bar_w;
  const int bh = g.bar_h;
  if (bw <= 0 || bh <= 0) return;
  // 双缓冲：失败就直接画到窗口（宁可闪也不能不显示）。
  HDC target = ensure_bar_mem(bw, bh) ? g.bar_mem : dc;
  Gdiplus::Graphics gfx(target);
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

  // 状态文字：hover 时换成「名称 · 键位」。工具条是独立小窗口（46px 高），画不了覆盖层
  // 那种浮在卡片外的提示条 —— 借用这一行是最省事又不丢可读性的做法。
  std::string text;
  const gui::Color* color = &p.text_secondary;
  if (g.bar_hover >= 0 && g.bar_hover < static_cast<int>(g.bar_items.size())) {
    const Session::BarItem& it = g.bar_items[static_cast<std::size_t>(g.bar_hover)];
    text = bar_item_name(it);
    const std::string key = it.cmd != kCmdNone ? bar_cmd_key(it.cmd) : std::string();
    if (!key.empty()) {
      text += " · ";
      text += key;
    }
    color = &p.text_primary;
  } else if (g.paused) {
    // 暂停是用户主动做的动作，文案要直接告诉「怎么继续」，否则用户会以为会话卡住了。
    text = "已暂停 · 按 P 继续";
    color = &p.caution;
  } else if (g.st.lost) {
    text = "滚得太快了，往回滚一点";
    color = &p.caution;
  } else if (g.st.full) {
    text = "已达最大长度";
  } else if (g.annot_tool >= 0) {
    text = std::string(am::tool_label(static_cast<am::Tool>(g.annot_tool))) +
           " · 在选区里拖动绘制 · 选指针回到页面";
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

  // 按钮：图标（与覆盖层 toolbar 同一套 glyph、同一组 hover/选中色）。
  for (std::size_t i = 0; i < g.bar_items.size(); ++i) {
    const Session::BarItem& item = g.bar_items[i];
    bool active = false;
    bool is_color = false;
    bool is_thick = false;
    int index = -1;
    if (item.slot == kOverlaySlotPointer) {
      active = g.annot_tool < 0;
    } else if (item.slot >= kOverlaySlotToolFirst &&
               item.slot < kOverlaySlotToolFirst + am::kToolCount) {
      active = g.annot_tool == item.slot - kOverlaySlotToolFirst;
    } else if (item.slot >= kOverlaySlotColorFirst &&
               item.slot < kOverlaySlotColorFirst + kOverlaySlotColorCount) {
      is_color = true;
      index = item.slot - kOverlaySlotColorFirst;
      active = g.annot_color == gui::shot_toolbar::kColors[index];
    } else if (item.slot >= kOverlaySlotThicknessFirst &&
               item.slot < kOverlaySlotThicknessFirst + kOverlaySlotThicknessCount) {
      is_thick = true;
      index = item.slot - kOverlaySlotThicknessFirst;
      active = g.annot_thickness == gui::shot_toolbar::kSizes[index];
    }
    const bool hovered = g.bar_hover == static_cast<int>(i);
    if (active) {
      fill_rounded_safe(&gfx, item.rect, p.accent_subtle, static_cast<float>(scaled(5)));
      draw_rounded_stroke(&gfx, item.rect, p.accent, static_cast<float>(scaled(5)));
    } else if (hovered) {
      fill_rounded_safe(&gfx, item.rect, p.control_hover, static_cast<float>(scaled(5)));
    }
    if (is_color) {
      const gui::RectF dot(item.rect.x + scaled(3), item.rect.y + scaled(7),
                           item.rect.w - scaled(6), item.rect.h - scaled(14));
      Gdiplus::SolidBrush brush(Gdiplus::Color(
          255, static_cast<BYTE>((gui::shot_toolbar::kColors[index] >> 16) & 0xFF),
          static_cast<BYTE>((gui::shot_toolbar::kColors[index] >> 8) & 0xFF),
          static_cast<BYTE>(gui::shot_toolbar::kColors[index] & 0xFF)));
      gfx.FillRectangle(&brush, static_cast<INT>(dot.x), static_cast<INT>(dot.y),
                        static_cast<INT>(dot.w), static_cast<INT>(dot.h));
      draw_rounded_stroke(&gfx, dot, active ? p.accent : p.stroke_strong, 3.0f);
      continue;
    }
    if (is_thick) {
      const int px = gui::shot_toolbar::kSizes[index];
      Gdiplus::SolidBrush brush(Gdiplus::Color(255, p.text_primary.r, p.text_primary.g,
                                               p.text_primary.b));
      const float sz = std::min(static_cast<float>(scaled(px + 2)), item.rect.h - 8.0f);
      gfx.FillEllipse(&brush, item.rect.x + (item.rect.w - sz) / 2,
                      item.rect.y + (item.rect.h - sz) / 2, sz, sz);
      continue;
    }
    gui::shot_toolbar::draw_glyph(&gfx, item.slot, item.rect, active ? p.accent : p.text_primary);
  }
  gfx.Flush();
  if (target != dc) ::BitBlt(dc, 0, 0, bw, bh, target, 0, 0, SRCCOPY);
}

// 缩略图当前能表示多少画布行（3.35.8）：= min(画布行数, 缩略图行数 × 每像素行数)。
// 绘制、指示框、点击、拖动**共用这一个分母** —— 3.35.6 三处各用各的（rows / h /
// trows），长图超过「条高 × 每像素行数」后三者偏差随 pos 线性放大，用户看到的就是
// 「点一下跳到别处、框也框错段」。
int view_covered() {
  return sm::view_covered_rows(g.st.rows, g.trows, g.band);
}

// 条身 y 位置对应哪一行画布。跳转与指示框共用同一份换算 ——「点在条上哪」与「框画在
// 条上哪」必须是同一个映射，否则点下去跳到的地方与指示框对不上（用户会以为条坏了）。
int row_at_view_y(int y) {
  return sm::view_row_at_y(y, g.view_h, view_covered());
}

// 预览条后备缓冲（与工具条同款双缓冲，见 Session::view_mem 注释）。
void destroy_view_mem() {
  if (g.view_mem != nullptr) {
    ::DeleteDC(g.view_mem);
    g.view_mem = nullptr;
  }
  if (g.view_mem_bmp != nullptr) {
    ::DeleteObject(g.view_mem_bmp);
    g.view_mem_bmp = nullptr;
  }
  g.view_mem_w = 0;
  g.view_mem_h = 0;
}

bool ensure_view_mem(int w, int h) {
  if (g.view_mem != nullptr && g.view_mem_w == w && g.view_mem_h == h) return true;
  destroy_view_mem();
  HDC screen = ::GetDC(nullptr);
  g.view_mem = ::CreateCompatibleDC(screen);
  g.view_mem_bmp = ::CreateCompatibleBitmap(screen, w, h);
  ::ReleaseDC(nullptr, screen);
  if (g.view_mem == nullptr || g.view_mem_bmp == nullptr) {
    destroy_view_mem();
    return false;
  }
  ::SelectObject(g.view_mem, g.view_mem_bmp);
  g.view_mem_w = w;
  g.view_mem_h = h;
  return true;
}

// 预览条（3.35.6 起是**缩略图滚动条**）：缩略图 + 视口指示框。指示框 = 左边选区
// 当前显示画布 [st.pos, st.pos + h) 这一段在条上的位置 —— 点击 / 拖动 / 滚轮
// 条身即跳转到那里（见 jump_start 与 scroll_proc 的条身手势）。
void draw_view(HDC dc) {
  const int w = g.view_w;
  const int h = g.view_h;
  if (w <= 0 || h <= 0) return;
  // 双缓冲：失败就直接画到窗口（宁可闪也不能不显示）。
  HDC target = ensure_view_mem(w, h) ? g.view_mem : dc;
  const gui::Palette& p = gui::current_palette();
  Gdiplus::Graphics gfx(target);
  gfx.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
  fill_rect(&gfx, gui::RectF(0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h)), p.layer);

  BITMAPINFO bi{};
  bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bi.bmiHeader.biWidth = g.tw;
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  bi.bmiHeader.biCompression = BI_RGB;

  // 缩略图**纵向拉伸到整条**（3.35.8）：每像素代表 band 个画布行，条高 = 可见范围，
  // 这样「条上 y」「指示框」「点击落点」才是一个线性映射。旧版 1:1 直贴，trows 超过
  // 条高就只显示前段，而指示框仍按全量 rows 换算 —— 长图后段必然错位。
  // 只画「仍然属于当前画布」的行数：rows 回滚（页脚扣留）后尾部几行已不属于画布，
  // 继续画会让内容比指示框多出一截。
  const int covered = view_covered();
  const int draw_rows = g.band > 0 ? covered / g.band : 0;
  if (draw_rows > 0 && !g.thumb.empty()) {
    bi.bmiHeader.biHeight = -draw_rows;
    ::SetStretchBltMode(target, HALFTONE);
    ::SetBrushOrgEx(target, 0, 0, nullptr);
    ::StretchDIBits(target, 0, 0, g.tw, h, 0, 0, g.tw, draw_rows, g.thumb.data(), &bi,
                    DIB_RGB_COLORS, SRCCOPY);
  }

  // 视口指示框（3.35.6）：替代旧版「pos 处一条 2px 细线」—— 细线看不出「左边画面
  // 正在显示哪一段」，框能。半透明高亮 + 主题色描边看得见又不挡缩略图内容。
  if (covered > 0) {
    const int top = sm::view_y_at_row(g.st.pos, h, covered);
    int vis_h = sm::view_box_height(g.h, h, covered);  // 一屏 = 选区高那么多画布行
    if (top + vis_h > h) vis_h = h - top;
    if (vis_h > 0) {
      const Gdiplus::RectF box(0.0f, static_cast<float>(top), static_cast<float>(w),
                               static_cast<float>(vis_h));
      Gdiplus::SolidBrush brush(Gdiplus::Color(64, 79, 195, 247));  // 与 draw_frame 同主题色
      gfx.FillRectangle(&brush, box);
      Gdiplus::Pen pen(Gdiplus::Color(255, 79, 195, 247), 2.0f);
      gfx.DrawRectangle(&pen, box);
    }
  }

  // 顶部：当前行号读数；底部：操作提示（常驻印在条上 —— 这条能干什么不该靠猜）。
  const int row_no = std::min(std::max(g.st.pos, 0), std::max(g.st.rows - 1, 0)) + 1;
  const std::string top_label = "第 " + std::to_string(row_no) + " / " + std::to_string(g.st.rows);
  const float tlw = measure_text(top_label, 5);
  fill_rect(&gfx, gui::RectF(0.0f, 2.0f, static_cast<float>(w), static_cast<float>(scaled(16))),
            p.layer);
  draw_text(&gfx, top_label, (static_cast<float>(w) - tlw) / 2.0f, 2.0f, 5, p.text_secondary,
            false, 0.0f);
  const std::string hint = "点击 / 拖动定位 · 滚轮翻页";
  const float hww = measure_text(hint, 5);
  fill_rect(&gfx, gui::RectF(0.0f, static_cast<float>(h - scaled(20)), static_cast<float>(w),
                             static_cast<float>(scaled(18))),
            p.layer);
  draw_text(&gfx, hint, (static_cast<float>(w) - hww) / 2.0f, static_cast<float>(h - scaled(20)), 5,
            p.text_tertiary, false, 0.0f);
  gfx.Flush();
  if (target != dc) ::BitBlt(dc, 0, 0, w, h, target, 0, 0, SRCCOPY);
}

// ── 缩略图滚动条跳转（3.35.6，3.35.8 重写）──
//
// 目标画布行 R → 驱动页面滚动：合成 MOUSEEVENTF_WHEEL 事件发给页面（页面是前台窗口，
// WM_MOUSEWHEEL 本来就归它 —— 这正是长截图能让页面滚起来的那条链路），stitch 的 tick
// 每拍更新 st.pos，闭环校正到 |pos − R| ≤ 2 行。
//
// 3.35.6 的三个教训（用户实测「点一下就抢鼠标一直上下滚」）：
//   1. **绝不挪光标**：WM_MOUSEWHEEL 发给前台窗口，与光标位置无关。第一版每拍
//      SetCursorPos(选区中心)，用户光标被反复抢走 —— 这就是「抢鼠标」；
//   2. 每拍事件数按剩余距离算（1~3 个），近处固定一个 —— 一次灌太多会冲过头；
//   3. 多重停止条件：到达 / 非 lost 时连续无变化 / 总拍数 / 方向反转次数。
//
// 3.35.8 的两个回归（用户实测「点击预览条完全没滚动」）：
//   · **jump_stall 从不复位**：3.35.7 的 jump_start/jump_stop 只清 jump_ticks。任何
//     一次「90ms 内 pos 没变」的跳转都把 stall 留在 6，之后每次点击第一拍就
//     `++stall >= 6` 立刻停手 —— 页面一步都不滚；
//   · **合成事件被自己的低级钩子吞掉**：MOUSEEVENTF_WHEEL 不带坐标，系统按当前光标
//     位置填 MSLLHOOKSTRUCT.pt，而此刻光标必然停在预览条上（用户刚点的），于是
//     session_mouse 把它当成「用户在条上滚轮」吞掉、还顺手改了 target。
//     函数末尾的 jump_inject 标志与 dwExtraInfo 标记就是给钩子放行用的。
//
// 为什么不在消息回调里同步等页面滚完：滚动 + 拼接要几百毫秒，同步等会卡死 UI 线程，
// 抓帧 tick 一停，页面再怎么滚也拼不上。状态机：jump_start 登记目标并启动定时器，
// jump_tick 每拍补事件，jump_stop 收摊。
constexpr int kJumpTickMs = 15;
// 非 lost 时连续多少拍 pos 没变就停手（≈300ms）。90ms 太短：页面平滑滚动 + 30ms
// 抓帧采样根本来不及反映一次位移。
constexpr int kJumpStallTicks = 20;
constexpr int kJumpMaxTicks = 120;      // ≈1.8s 硬上限
constexpr int kJumpMaxReversals = 2;    // 过冲来回超过 2 次就停（防震荡）
constexpr int kJumpRowsPerNotch = 120;  // 一档滚轮的画布行估计（Chromium 约 100~120px）
constexpr ULONG_PTR kJumpMagic = 0x444D4A50;  // 'DMJP'：注入事件的 dwExtraInfo 标记

void jump_stop() {
  const bool was = g.jumping;
  g.jumping = false;
  // 复位必须无条件做：3.35.7 只在 !jumping 时早退，stall 一旦攒满就永久卡死。
  g.jump_ticks = 0;
  g.jump_stall = 0;
  g.jump_dir = 0;
  g.jump_reversals = 0;
  g.jump_inject = false;
  if (g.frame != nullptr && ::IsWindow(g.frame)) ::KillTimer(g.frame, kJumpTimer);
  if (was) invalidate_view();
}

void jump_start(int target_row) {
  if (!g.on || g.busy || g.paused || g.frame == nullptr || !::IsWindow(g.frame)) return;
  if (g.st.rows <= 0) return;
  g.jump_target = std::min(std::max(target_row, 0), g.st.rows - 1);
  // 目标被用户改动（拖动 / 再点一次）= 主动换方向，不该计入「过冲反转」。
  g.jump_dir = 0;
  g.jump_reversals = 0;
  if (!g.jumping) {
    g.jumping = true;
    g.jump_ticks = 0;
    g.jump_stall = 0;
    g.jump_last_pos = g.st.pos;
    ::SetTimer(g.frame, kJumpTimer, kJumpTickMs, nullptr);
  }
}

void jump_tick() {
  if (!g.jumping || g.frame == nullptr || !::IsWindow(g.frame)) {
    jump_stop();
    return;
  }
  const int rows = g.st.rows;
  if (rows <= 0) {
    jump_stop();
    return;
  }
  const int target = std::min(std::max(g.jump_target, 0), rows - 1);
  const bool changed = g.st.pos != g.jump_last_pos;
  if (changed) g.jump_last_pos = g.st.pos;
  // lost 时 pos 冻结，不代表页面没动 —— 不累计 stall，交给总拍数兜底（3.35.8）。
  g.jump_stall = sm::jump_stall_next(g.jump_stall, changed, g.st.lost);
  ++g.jump_ticks;
  if (sm::jump_should_stop(g.st.pos, target, g.jump_stall, g.jump_ticks, g.st.lost, kJumpStallTicks,
                           kJumpMaxTicks, g.jump_reversals, kJumpMaxReversals)) {
    jump_stop();
    return;
  }
  const int dir = target > g.st.pos ? 1 : -1;
  if (dir != g.jump_dir) {
    if (g.jump_dir != 0) ++g.jump_reversals;
    g.jump_dir = dir;
  }
  const int notches = sm::jump_notches(g.st.pos, target, kJumpRowsPerNotch);
  INPUT in{};
  in.type = INPUT_MOUSE;
  in.mi.dwFlags = MOUSEEVENTF_WHEEL;
  in.mi.mouseData = dir > 0 ? static_cast<LONG>(-WHEEL_DELTA) : static_cast<LONG>(WHEEL_DELTA);
  in.mi.dwExtraInfo = kJumpMagic;
  // 缩略图窗口是置顶窗口，光标停在这里时 SendInput 的滚轮会回到缩略图自身，
  // 页面不会滚动。把注入期间的光标临时放到截图区域中央，让系统把事件路由给页面，
  // 随后立即恢复用户光标位置，拖动缩略图时也不会改变用户看到的指针位置。
  POINT saved_cursor{};
  const bool have_cursor = ::GetCursorPos(&saved_cursor) != FALSE;
  if (have_cursor) {
    const POINT page_pt{g.sel.left + g.w / 2, g.sel.top + g.h / 2};
    ::SetCursorPos(page_pt.x, page_pt.y);
  }
  g.jump_inject = true;
  for (int i = 0; i < notches; ++i) ::SendInput(1, &in, sizeof(in));
  g.jump_inject = false;
  if (have_cursor) ::SetCursorPos(saved_cursor.x, saved_cursor.y);
}

// ── 窗口过程 ──

// 会话期间的低级鼠标钩子：只吃右键（DOWN + UP），转成 kMsgScrollCancel。
// 为什么需要它：选区在帧窗口里是镂空的，选区内的右键会直接落到页面（弹出浏览器右键菜单）。
// 这里吞掉 DOWN/UP 两条，页面既收不到右键菜单、我们也能像覆盖层一样「右键即取消」。
// 代价（与热键同性质）：会话这几十秒内，**任何**窗口上的右键都会被吃掉 —— 会话是显式模态
// 操作，这个取舍与覆盖层一致（覆盖层整屏占住时同样是它先收到右键）。
// 工具条点击（3.35.1）：**按下就分发**。上一版只在 WM_LBUTTONUP 里命中，UP 的坐标
// 稍有偏差、或按下与抬起之间鼠标动了一格，整次点击就被丢掉 —— 用户看到的是
// 「点了没反应」。工具条没有「按住后拖出取消」的需求，按下即触发更稳。
// 执行一个动作类命令（点击与热键共用一份，避免「按钮能点、热键行为不同」）。
void do_bar_cmd(int cmd) {
  switch (cmd) {
    case kCmdCopy:
      do_copy();
      return;
    case kCmdSaveAs:
      do_save_as();
      return;
    case kCmdPin:
      do_pin();
      return;
    case kCmdUndo:
      if (!g.doc.undo()) gui::toast_queue().push("没有可撤销的操作", Tone::Neutral);
      break;
    case kCmdRedo:
      if (!g.doc.redo()) gui::toast_queue().push("没有可重做的操作", Tone::Neutral);
      break;
    case kCmdClear:
      g.doc.clear();
      break;
    case kCmdClose:
      do_cancel();
      return;
    default:
      return;
  }
  redraw_annot();
  invalidate_bar();
}

void bar_click_at(float px, float py) {
  if (g.busy) return;
  for (const Session::BarItem& item : g.bar_items) {
    if (!item.rect.contains(px, py)) continue;
    debug_log::append(L"screenshot.log",
                      "scroll bar click slot=" + std::to_string(item.slot) +
                          " cmd=" + std::to_string(item.cmd));
    if (item.cmd != kCmdNone) {
      do_bar_cmd(item.cmd);
      return;
    }
    // 笔刷项：工具 / 颜色 / 线宽。只改当前笔刷，不碰画布。
    if (item.slot == kOverlaySlotPointer) {
      set_annot_tool(-1);
    } else if (item.slot >= kOverlaySlotToolFirst &&
               item.slot < kOverlaySlotToolFirst + am::kToolCount) {
      set_annot_tool(item.slot - kOverlaySlotToolFirst);
    } else if (item.slot >= kOverlaySlotColorFirst &&
               item.slot < kOverlaySlotColorFirst + kOverlaySlotColorCount) {
      g.annot_color = gui::shot_toolbar::kColors[item.slot - kOverlaySlotColorFirst];
    } else if (item.slot >= kOverlaySlotThicknessFirst &&
               item.slot < kOverlaySlotThicknessFirst + kOverlaySlotThicknessCount) {
      g.annot_thickness = gui::shot_toolbar::kSizes[item.slot - kOverlaySlotThicknessFirst];
    }
    invalidate_bar();
    return;
  }
}

LRESULT CALLBACK session_mouse(int code, WPARAM wp, LPARAM lp) {
  if (code != HC_ACTION) return ::CallNextHookEx(nullptr, code, wp, lp);
  HWND frame = g.frame;
  if (frame == nullptr || !::IsWindow(frame)) return ::CallNextHookEx(nullptr, code, wp, lp);
  // 输出动作 / 另存为模态对话框期间不拦截任何鼠标：否则选区内的点击会被标注钩子吞掉，
  // 对话框点不到；更糟的是这些点击还会被投递成新标注，对话框返回后混进刚合成的保存图。
  if (g.busy) return ::CallNextHookEx(nullptr, code, wp, lp);

  if (wp == WM_RBUTTONDOWN || wp == WM_RBUTTONUP) {
    if (wp == WM_RBUTTONUP) ::PostMessageW(frame, kMsgScrollCancel, 0, 0);
    return 1;  // 吞掉：不让页面弹右键菜单，也不让别的窗口收到
  }

  // 缩略图滚动条（3.35.6）：条身上的滚轮 = 翻页跳转。会话窗口是 NOACTIVATE 的，
  // **收不到 WM_MOUSEWHEEL**（滚轮只发给前台/焦点窗口 —— 这正是长截图能让页面滚起来
  // 的前提），所以只能在钩子里拦。吞掉事件：页面不该跟着滚。
  if (wp == WM_MOUSEWHEEL) {
    const MSLLHOOKSTRUCT* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lp);
    // 自己注入的跳转事件必须放行（3.35.8）：此时光标就停在条上，不放行就会被下面
    // 这段吞掉、还顺手改掉 target —— 页面永远收不到滚轮，表现为「点击完全没反应」。
    // 标志位之外再认一次 dwExtraInfo：钩子回调与 SendInput 的同步性不该被依赖。
    if (g.jump_inject || ms->dwExtraInfo == kJumpMagic) {
      return ::CallNextHookEx(nullptr, code, wp, lp);
    }
    if (g.view != nullptr && ::PtInRect(&g.view_rect, ms->pt)) {
      // 以**当前视口**为基准翻页，而不是光标所在行：光标停在条上某处不动时，
      // 用光标行会让每次滚轮都先跳回那一点（3.35.7 的手感问题）。
      const int delta = static_cast<short>(HIWORD(wp));
      jump_start(g.st.pos + (delta > 0 ? -g.h : g.h));  // 向上滚轮 = 看更前面的内容
      return 1;
    }
    return ::CallNextHookEx(nullptr, code, wp, lp);
  }

  // 直接标注（3.35.0）：只有**选中了工具**才截获左键；指针模式下左键照常给页面
  // （「加载更多」「展开」这类按钮还得能点）。钩子里只做坐标判断 + 投递，不做慢活。
  if (g.annot_tool < 0) return ::CallNextHookEx(nullptr, code, wp, lp);
  const MSLLHOOKSTRUCT* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lp);
  const POINT pt = ms->pt;
  const bool inside = pt.x >= g.sel.left && pt.x < g.sel.right && pt.y >= g.sel.top &&
                      pt.y < g.sel.bottom;
  if (!inside || ::PtInRect(&g.bar_rect, pt) || ::PtInRect(&g.view_rect, pt)) {
    return ::CallNextHookEx(nullptr, code, wp, lp);
  }
  switch (wp) {
    case WM_LBUTTONDOWN:
      if (!inside) break;  // 选区外（工具栏、页面别处）放行
      // 同步置位：PostMessage 是异步的，等 frame 处理完 kMsgAnnotDown 时，头几帧
      // WM_MOUSEMOVE 已经漏给页面了（页面上的 hover/拖拽反馈会跟着动，看起来像
      // 「有东西在操控鼠标」）。annot_down 里判定失败会再置回 false。
      g.annot_active = true;
      ::PostMessageW(frame, kMsgAnnotDown, static_cast<WPARAM>(pt.x),
                     static_cast<LPARAM>(pt.y));
      return 1;
    case WM_MOUSEMOVE: {
      if (!g.annot_active) break;
      // **绝不吞 mousemove**（3.35.5）。真实鼠标的光标由系统先移动、再发这条消息，
      // 吞掉不影响；但**注入**的鼠标（远程桌面 / ToDesk / 向日葵 / UU 远程 / CrossDesk
      // 这类）本质就是「发消息」—— 被吞掉后光标完全不动，用户看到的是
      // 「按住左键鼠标移动不了」。只吞 DOWN / UP 就够：页面收不到 down，不会拖拽或选中。
      // 16ms 节流只是我们自己更新草稿的频率，与是否放行无关。
      const ULONGLONG now = ::GetTickCount64();
      if (now - g.annot_last_post >= 16) {
        g.annot_last_post = now;
        ::PostMessageW(frame, kMsgAnnotMove, static_cast<WPARAM>(pt.x),
                       static_cast<LPARAM>(pt.y));
      }
      break;
    }
    case WM_LBUTTONUP:
      if (!g.annot_active) break;
      ::PostMessageW(frame, kMsgAnnotUp, static_cast<WPARAM>(pt.x),
                     static_cast<LPARAM>(pt.y));
      return 1;
    default:
      break;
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
  // 缩略图滚动条（3.35.6）：**单击条身**跳到该行；**按住拖动**跟手连续跳转
  // （滚动条手感：往下拖 = 看更下面的内容）。旧的「双击放大」已移除 ——
  // 放大态拖动闪烁、且看不清（用户反馈），跳转需求由滚动条承担。
  if (h == g.view && m == WM_LBUTTONDOWN) {
    ::SetCapture(h);
    g.view_dragging = true;
    g.view_drag_y = static_cast<short>(HIWORD(lp));
    g.view_drag_row = row_at_view_y(g.view_drag_y);
    jump_start(g.view_drag_row);
    return 0;
  }
  if (h == g.view && m == WM_MOUSEMOVE && ::GetCapture() == h) {
    if (!g.view_dragging) return 0;
    const int y = static_cast<short>(HIWORD(lp));
    if (std::abs(y - g.view_drag_y) < 3 && g.jumping) return 0;  // 手抖不重复发
    // 跟手换算：条身像素位移 → 画布行位移，分母必须是**缩略图覆盖的行数**（与绘制
    // 同一基准），不是全量 rows —— 长图用 rows 会让拖动比例越拖越飘。
    // 用 64 位中间量：covered × 像素位移在大画布 + 快速甩动下会溢出 int。
    // 以按下点为锚做绝对换算：累加会在 covered 变化（band 翻倍）时累积误差。
    const int covered = std::max(view_covered(), 1);
    const long long dy_rows =
        static_cast<long long>(y - g.view_drag_y) * covered / std::max(g.view_h, 1);
    jump_start(g.view_drag_row + static_cast<int>(dy_rows));
    return 0;
  }
  if (h == g.view && m == WM_LBUTTONUP) {
    if (::GetCapture() == h) ::ReleaseCapture();
    g.view_dragging = false;
    return 0;
  }
  // capture 被抢（Alt+Tab / 别的窗口 SetCapture）时收掉拖动状态，否则下次在条上
  // 移动鼠标仍按「拖动中」处理（3.35.8）。
  if (h == g.view && m == WM_CAPTURECHANGED) {
    g.view_dragging = false;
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
  // 工具条：按下即分发（见 bar_click_at 的注释）。抬起不做事，避免一次点击触发两回。
  if (h == g.bar && m == WM_LBUTTONDOWN) {
    bar_click_at(static_cast<float>(static_cast<short>(LOWORD(lp))),
                 static_cast<float>(static_cast<short>(HIWORD(lp))));
    return 0;
  }
  if (h == g.frame) {
    switch (m) {
      case WM_HOTKEY:
        if (g.busy) return 0;  // 输出 / 模态对话框期间忽略队列里迟到的热键
        // Enter = 复制、Esc = 取消、P = 暂停/继续 是固定硬键；其余动作 / 工具来自可配置
        // chord（3.42.0，id = kHotItemBase + ItemId）。
        if (wp == kHotCopy) {
          do_copy();
          return 0;
        }
        if (wp == kHotCancel) {
          do_cancel();
          return 0;
        }
        if (wp == kHotPause) {
          toggle_pause();
          return 0;
        }
        // 可配置 chord：动作或工具。
        if (wp >= kHotItemBase && wp < kHotItemBase + static_cast<UINT_PTR>(tcfg::kItemCount)) {
          const tcfg::ItemId id = static_cast<tcfg::ItemId>(wp - kHotItemBase);
          const int cmd = barcmd_of_item(id);
          if (cmd != kCmdNone) {
            do_bar_cmd(cmd);
          } else if (id == tcfg::ItemId::Pointer) {
            set_annot_tool(-1);
            invalidate_bar();
          } else if (item_tool_index(id) >= 0) {
            set_annot_tool(item_tool_index(id));
            invalidate_bar();
          }
          return 0;
        }
        // 工具位置快捷键 Ctrl+1..9（前 9 个可见工具项）/ Shift+1..9 选色 / Ctrl+[ ] 线宽。
        if (wp >= kHotToolFirst && wp < kHotToolFirst + 9) {
          const int want = static_cast<int>(wp - kHotToolFirst);
          int ti = 0;
          int target = -1;
          for (const tcfg::Item& it : g.opt.toolbar.items) {
            if (!bar_item_shown(it)) continue;
            if (it.id == tcfg::ItemId::Pointer || item_tool_index(it.id) >= 0) {
              if (ti == want) {
                target = (it.id == tcfg::ItemId::Pointer) ? -1 : item_tool_index(it.id);
                break;
              }
              ++ti;
            }
          }
          set_annot_tool(target);
          invalidate_bar();
          return 0;
        }
        if (wp >= kHotColorFirst && wp < kHotColorFirst + 9) {
          g.annot_color = gui::shot_toolbar::kColors[wp - kHotColorFirst];
          invalidate_bar();
          return 0;
        }
        if (wp == kHotThickMinus || wp == kHotThickPlus) {
          int index = 0;
          for (int i = 0; i < kOverlaySlotThicknessCount; ++i) {
            if (gui::shot_toolbar::kSizes[i] == g.annot_thickness) {
              index = i;
              break;
            }
          }
          const int next = index + (wp == kHotThickPlus ? 1 : -1);
          if (next >= 0 && next < kOverlaySlotThicknessCount) {
            g.annot_thickness = gui::shot_toolbar::kSizes[next];
          }
          invalidate_bar();
          return 0;
        }
        return 0;
      case WM_TIMER:
        if (wp == kTimerTick) tick();
        if (wp == kJumpTimer) jump_tick();
        return 0;
      // 直接标注：钩子投递过来的左键三件套（屏幕坐标）。
      case kMsgAnnotDown:
        annot_down(static_cast<int>(wp), static_cast<int>(lp));
        return 0;
      case kMsgAnnotMove:
        annot_move(static_cast<int>(wp), static_cast<int>(lp));
        return 0;
      case kMsgAnnotUp:
        annot_up(static_cast<int>(wp), static_cast<int>(lp));
        return 0;
      case WM_DESTROY: {
        // 跳转状态机先收摊：还原光标 + 杀定时器（会话销毁后 jump_tick 的
        // IsWindow 守卫也会兜住，但那时光标已经没机会还原了）。
        jump_stop();
        destroy_view_mem();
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
        const HWND anno = g.anno;
        g.bar = nullptr;
        g.view = nullptr;
        g.anno = nullptr;
        if (bar != nullptr && ::IsWindow(bar)) ::DestroyWindow(bar);
        if (view != nullptr && ::IsWindow(view)) ::DestroyWindow(view);
        if (anno != nullptr && ::IsWindow(anno)) ::DestroyWindow(anno);
        const HWND draft = g.draft_wnd;
        g.draft_wnd = nullptr;
        if (draft != nullptr && ::IsWindow(draft)) ::DestroyWindow(draft);
        destroy_anno_dib();
        destroy_draft_dib();
        destroy_bar_mem();
        if (g.annot_edit != nullptr) {
          const HWND edit = g.annot_edit;
          g.annot_edit = nullptr;  // 先清：WM_KILLFOCUS 会再进来一次
          ::DestroyWindow(edit);
        }
        // 会话结束留一行：rows 与选区高 h 的关系就是「滚动手势有没有被接住」的结论
        // （rows == h 表示一帧都没拼进去）。用户回贴日志时这一行最有信息量。
        {
          char line[96];
          std::snprintf(line, sizeof(line), "scroll end rows=%d h=%d lost=%d",
                        g.st.rows, g.st.h, g.st.lost ? 1 : 0);
          debug_log::append(L"screenshot.log", line);
        }
        release_pixel_buffers();
        g.frame = nullptr;
        g.on = false;
        g.quiet = 0;
        g.fast = 0;
        g.tick_ms = kTickMs;
        g.busy = false;
        g.paused = false;
        g.doc = gui::annot_math::Doc{};
        g.annot_tool = -1;
        g.annot_active = false;
        g.annot_draft = am::Shape{};
        g.bar_items.clear();
        g.bar_hover = -1;
        g.view_dragging = false;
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
                   {static_cast<int>(kHotPinP), MOD_CONTROL, 'P', "Ctrl+P"},
                   {static_cast<int>(kHotUndo), MOD_CONTROL, 'Z', "Ctrl+Z"},
                   {static_cast<int>(kHotRedo), MOD_CONTROL, 'Y', "Ctrl+Y"}};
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
  // 标注键盘（3.35.1）：全部 best-effort —— 被别的软件占了也只记日志，点图标照样能用。
  for (int i = 0; i < 9; ++i) {
    if (!::RegisterHotKey(g.frame, static_cast<int>(kHotToolFirst) + i, MOD_CONTROL,
                          static_cast<UINT>('1' + i))) {
      debug_log::append(L"screenshot.log",
                        "scroll: Ctrl+" + std::to_string(i + 1) + " 注册失败（图标仍可用）");
    }
    if (!::RegisterHotKey(g.frame, static_cast<int>(kHotColorFirst) + i, MOD_SHIFT,
                          static_cast<UINT>('1' + i))) {
      debug_log::append(L"screenshot.log",
                        "scroll: Shift+" + std::to_string(i + 1) + " 注册失败（色块仍可用）");
    }
  }
  ::RegisterHotKey(g.frame, static_cast<int>(kHotThickMinus), MOD_CONTROL, VK_OEM_4);
  ::RegisterHotKey(g.frame, static_cast<int>(kHotThickPlus), MOD_CONTROL, VK_OEM_6);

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
  // 宽度按工具条内容算（19 个方按钮 + 9 色块 + 5 线宽 + 4 处段间分隔），
  // 左侧留 200px 给状态文字 / hover 名称。
  const BarMetrics bm = bar_metrics(std::max(vw - scaled(32), scaled(240)));
  g.bar_btn = bm.btn;
  g.bar_gap = bm.gap;
  g.bar_pad = bm.pad;
  g.bar_sep = bm.sep;
  g.bar_color_w = bm.color_w;
  g.bar_thick_w = bm.thick_w;
  const int bar_h = std::max(scaled(kBarH), bm.btn + bm.pad * 2);
  const int bar_w = std::min(bm.content_w + scaled(200), std::max(vw - scaled(8), bm.content_w));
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
  // 缓存两块 UI 的屏幕矩形给鼠标钩子（见 Session::bar_rect 的注释）。
  g.bar_rect = RECT{bar_x, bar_y, bar_x + bar_w, bar_y + bar_h};
  g.view_rect = RECT{view_x, sel.top, view_x + view_w, sel.top + g.h};

  // 透明标注层（3.35.0）：盖住选区但**完全不吃鼠标**（WS_EX_TRANSPARENT 让左键/滚轮
  // 穿透到页面），绘制走 UpdateLayeredWindow。必须排除出抓屏 —— 它正好压在选区上，
  // 不排除的话下一帧 BitBlt 会把标注「烧」进画布（矢量标注又画一遍 = 双重污染，且不可撤销）。
  g.anno = ::CreateWindowExW(
      WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_TRANSPARENT,
      kScrollClass, L"", WS_POPUP, sel.left, sel.top, g.w, g.h, nullptr, nullptr, nullptr,
      nullptr);
  if (g.anno == nullptr) {
    error = "长截图标注层创建失败";
    return false;
  }
  if (!::SetWindowDisplayAffinity(g.anno, WDA_EXCLUDEFROMCAPTURE)) {
    // 排除不了就**不启用**直接标注（工具点了会提示），但窗口留着 —— 销毁它会让
    // 「点了工具却什么都没发生」，用户只会以为坏了。宁可不给这个功能，也不能让标注
    // 被 BitBlt 烧进画布（那是不可撤销的污染）。
    debug_log::append(L"screenshot.log", "scroll: 标注层无法排除出抓屏，直接标注已关闭");
    g.anno_capture_safe = false;
  }
  if (g.anno != nullptr) {
    // 标注层覆盖整个选区，而工具栏可能回退到选区内部 —— 必须把它压到工具栏下面，
    // 否则鼠标停在工具栏上时看到的是一块透明标注层（点不到按钮）。
    ::SetWindowPos(g.anno, g.bar, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
  }

  // 草稿层：同款分层窗口，但尺寸只有草稿包围盒那么大（初始 1×1，拖动时才更新）。
  // 拖动期间 tick 已经冻结抓帧，所以不需要排除出抓屏。
  g.draft_wnd = ::CreateWindowExW(
      WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_TRANSPARENT,
      kScrollClass, L"", WS_POPUP, sel.left, sel.top, 1, 1, nullptr, nullptr, nullptr, nullptr);
  if (g.draft_wnd != nullptr) {
    ::SetWindowPos(g.draft_wnd, g.anno != nullptr ? g.anno : g.bar, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
  }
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
  if (!screenshot::stitch::start(g.st, g.w, g.h)) {
    error = "长截图画布初始化失败";
    release_pixel_buffers();
    return false;
  }
  // 拼接策略（3.34.0，设置页「截图 → 行为」）：顶部固定区默认开，侧栏继承默认关。
  g.st.sticky_top = g.opt.stitch_sticky_top;
  g.st.side_fixed = g.opt.stitch_side_fixed;
  g.tw = std::max(scaled(kViewW) - scaled(12), 8);
  g.tcap = kThumbMaxRows;
  // 每缩略行覆盖的画布行数（3.35.8）：缩略图横向压缩 w→tw，纵向按同一比例定 band，
  // 才能让「条身像素 ↔ 画布行」保持近似等比（拖动手感）。之后长图超范围会翻倍。
  g.band = std::max(g.w / std::max(g.tw, 1), 1);
  g.thumb.assign(static_cast<std::size_t>(g.tw) * g.tcap, 0);
  g.trows = 0;
  g.quiet = 0;
  g.busy = false;
  g.bar_hover = -1;
  g.bar_items.clear();
  g.paused = false;
  g.doc = gui::annot_math::Doc{};
  g.annot_tool = -1;
  g.annot_active = false;
  g.annot_draft = am::Shape{};
  g.anno = nullptr;
  g.anno_shown = false;
  g.draft_wnd = nullptr;
  g.draft_shown = false;
  g.anno_capture_safe = true;

  // 抓一次全屏拿显示器清单（DPI scale 用）+ 首帧（此刻页面与刚才的截图一致）。
  {
    screenshot::Snapshot snap;
    std::string err;
    if (!screenshot::take("auto", snap, err)) {
      error = "长截图首帧抓取失败：" + err;
      release_pixel_buffers();
      return false;
    }
    g.tiles = snap.tiles;
    if (!ensure_capture_dib()) {
      error = "长截图首帧缓冲创建失败";
      screenshot::free_snapshot(snap);
      release_pixel_buffers();
      return false;
    }
    screenshot::copy_rect(snap, sel, g.cap_bits, g.w * 4);
    screenshot::free_snapshot(snap);
  }

  if (!create_windows(sel, error)) {
    end();
    return false;
  }

  if (!screenshot::stitch::stitch_frame_borrowed(
          g.st, static_cast<const uint32_t*>(g.cap_bits))) {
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
  else release_pixel_buffers();  // 建窗前失败也必须释放首帧和画布缓存。
}

bool active() { return g.on; }
HWND hwnd() { return g.frame; }

}  // namespace gui::screenshot_scroll
