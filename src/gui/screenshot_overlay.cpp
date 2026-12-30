// 截图覆盖层实现。
//
// 文件较长但结构固定，按顺序读即可：
//   1. 全局状态与几何辅助
//   2. 工具栏布局（纯几何，绘制与命中同源）
//   3. 绘制（glyph / 工具栏 / 放大镜 / 主 render）
//   4. 输入处理（鼠标 / 键盘 / 文字输入）
//   5. 输出（复制 / 保存 / 贴图 / 关闭）
//   6. 窗口过程与生命周期
#include "gui/screenshot_overlay.h"

#include <objbase.h>
#include <windows.h>
#include <windowsx.h>  // GET_X_LPARAM / GET_Y_LPARAM

#include <gdiplus.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

#include "gui/annot_math.h"
#include "gui/canvas_view.h"
#include "gui/pin_window.h"
#include "gui/screenshot_math.h"
#include "gui/shot_toolbar.h"
#include "gui/shot_toolbar_config.h"
#include "gui/shot_toolbar_order.h"
#include "gui/theme.h"
#include "gui/ui_ids.h"
#include "gui/widgets.h"
#include "screenshot/annot.h"
#include "screenshot/capture.h"
#include "screenshot/image_io.h"
#include "screenshot/snap.h"

namespace gui::screenshot_overlay {
namespace {

namespace sm = gui::screenshot_math;
namespace am = gui::annot_math;
namespace cv = gui::canvas_view;

const wchar_t* kClass = L"dormouse_screenshot_overlay";
// 元素识别工作线程回报（避开 ui_ids.h 已占用的 WM_APP+5..12）。
constexpr UINT kMsgSnapReady = WM_APP + 13;
constexpr UINT_PTR kIdleTimer = 0x5C01;
constexpr UINT kIdleTimerMs = 400;

// 手柄边长与抓取容差（逻辑像素，按 DPI 缩放后使用）。
constexpr int kHandleSize = 8;
constexpr int kGrabTolerance = 4;
constexpr int kMinSelection = 4;
constexpr int kMagnifierCols = 25;
constexpr int kMagnifierRows = 19;

struct State {
  HWND hwnd = nullptr;
  screenshot::Snapshot snap;
  Options opt;
  bool active = false;
  bool editing = false;  // 已选定选区，进入标注阶段
  bool edit_touched = false;  // 编辑阶段已在截图区域发生过操作

  // 选区
  RECT sel{};
  bool dragging_sel = false;
  sm::PointI drag_start{};
  sm::Handle drag_handle = sm::Handle::None;
  RECT handle_base{};
  sm::PointI handle_origin{};
  // 指针工具下拖选区本体（平移整个截图范围）。与「拖手柄改尺寸」是两条独立的手势，
  // 共用 drag_handle 会让「在选区内按下」被误判成 resize。
  bool moving_sel = false;
  RECT move_base{};
  sm::PointI move_origin{};

  // 标注
  am::Doc doc;
  int tool = -1;  // -1 = 指针（选中 / 移动）
  uint32_t color = 0xFFFF3B30;
  int thickness = 3;
  bool drawing = false;
  am::Shape draft;
  int dragging_shape = -1;
  sm::PointI shape_origin{};
  am::Shape shape_base;

  // 文字输入（原生 EDIT 子窗口，Enter 提交 / Esc 取消 / 失焦提交）
  //
  // 为什么用原生 EDIT 而不是自己处理 WM_CHAR：中文必须走 IME，而 IME 的候选窗定位依赖
  // 真实的光标/组合窗口配合，自绘输入法编辑器是另一个量级的工作。
  // 但**外观必须自己控**：原生 EDIT 默认是系统白底黑字，直接贴在暗幕上就是一个刺眼的白框，
  // 且深色主题下白色文字会与白色背景一起消失（用户实测「输入的文字看不见」）。
  // 颜色在 overlay_proc 的 WM_CTLCOLOREDIT 里按调色板下发（见下方），不要用 ES_* 样式去凑。
  HWND edit = nullptr;
  // 提交时文字要落到的位置（虚屏坐标）。**没有它就会跑到屏幕左上角** —— commit_text 里
  // 新形状的 rect 是默认构造（0,0），只补 w/h 就会出现「文字全叠在原点」。
  sm::PointI text_anchor{};
  int text_shape = -1;
  WNDPROC edit_old_proc = nullptr;
  // 编辑框配色：背景取「点击处那一像素」的颜色、文字取它的对比色，
  // 于是输入时看不到刺眼的白底，文字也永远与背景有对比（深浅截图上都看得见）。
  HBRUSH text_bg_brush = nullptr;
  COLORREF text_fg = RGB(255, 255, 255);
  COLORREF text_bg = RGB(0, 0, 0);
  bool edit_numeric = false;  // 当前 EDIT 是「线宽数字框」：提交时写入 g.thickness，不建文字标注

  // 悬停（工具栏项命令号）
  Cmd hover = CMD_NONE;

  // 元素识别
  std::vector<screenshot::snap::Candidate> chain;
  int chain_index = 0;
  screenshot::snap::Daemon daemon;
  int64_t last_chain_ms = 0;

  // 光标与放大镜
  POINT cursor{};
  bool cursor_inside = false;

  // 后备缓冲
  HDC mem_dc = nullptr;
  HBITMAP mem_bmp = nullptr;
  HGDIOBJ mem_old = nullptr;
  int mem_w = 0;
  int mem_h = 0;

  // 覆盖层内的短提示（「已复制」这类，不打断交互）
  std::string toast;
  int64_t toast_until = 0;
  bool toast_error = false;

  // 绘制节流：鼠标移动会疯狂触发 WM_PAINT，4K 全屏重绘 60fps 没有意义。
  int64_t last_paint_ms = 0;

  // ── 长图标注（画布模式，3.34.0）──
  //
  // canvas_mode = true 时整条坐标链换成「画布坐标」：客户区点经 view 反算到画布，
  // 绘制经 view 正算回客户区。普通截图的代码路径一行不改（zoom=1、pan=0 时两者等价），
  // 但**不要**在画布模式里复用 g.sel / 手柄 / 放大镜 —— 那些都假设画布就是屏幕。
  bool canvas_mode = false;
  const uint8_t* canvas_px = nullptr;  // BGRA，外置持有（会话的编辑缓冲）
  int canvas_w = 0;
  int canvas_h = 0;
  int canvas_pitch = 0;
  RECT canvas_screen{};                // 画布模式下的虚屏矩形（没有 snap 可读）
  cv::View view;                       // 缩放 + 平移
  am::Doc* doc_ext = nullptr;          // 会话持有的标注文档
  CanvasFinish canvas_cb = nullptr;
  void* canvas_ctx = nullptr;
  // 贴图编辑模式（3.42.0）：与 canvas_mode 近乎同构，但底图是**自有可变**缓冲（可裁切），
  // 结束时不交给会话而是写回当前贴图。工具栏据此切到 PinEdit 作用域（隐藏贴图按钮）。
  bool pin_edit_mode = false;
  std::vector<uint8_t> pin_edit_pixels;  // 自有 BGRA 工作缓冲（pin_edit_mode 时 canvas_px 指向它）
  PinEditFinish pin_edit_cb = nullptr;
  void* pin_edit_ctx = nullptr;
  // 裁切（3.42.0，仅贴图编辑）：拖动定义矩形 → 应用后裁工作图、平移标注。
  bool crop_mode = false;         // 已选中「裁切」工具、正在拖/待应用
  bool crop_dragging = false;
  sm::Handle crop_handle = sm::Handle::None;
  sm::RectI crop_rect{};
  sm::PointI crop_drag_start{};
  // 裁切撤销栈（每项是裁切前的一份工作图快照 + 标注快照）。
  struct CropSnapshot {
    std::vector<uint8_t> pixels;
    int w = 0;
    int h = 0;
    std::vector<am::Shape> shapes;
  };
  std::vector<CropSnapshot> crop_history;
  // 平移手势（中键 / 空格+左键 / 指针工具在空白处拖动）
  bool panning = false;
  POINT pan_origin{};
  int pan_start_x = 0;
  int pan_start_y = 0;

  Diagnostics diag;
  FinishCallback cb = nullptr;
  void* cb_ctx = nullptr;
};

State g;

// 工具栏的调色板与线宽档位。**必须只有这一份**：绘制（draw_toolbar）、点击（apply_toolbar_command）
// 与键盘快捷键（数字键选色、[ ] 调线宽）三处都要用，各写一份迟早对不上 ——
// 那种「键盘选的色与色块高亮不一致」的错误极难被发现。
// 3.35.0 起真值在 gui/shot_toolbar.h（长截图工具条也用同一份），这里只留别名。
constexpr const uint32_t (&kOverlayColors)[kOverlaySlotColorCount] = shot_toolbar::kColors;
constexpr const int (&kOverlaySizes)[kOverlaySlotThicknessCount] = shot_toolbar::kSizes;
// 线宽数字框的取值范围（点数字框可直接输入，[ ] 键每次 ±1）。
constexpr int kThicknessMin = 1;
constexpr int kThicknessMax = 64;

// ───────────────────────── 基础 ─────────────────────────

int64_t now_ms() { return static_cast<int64_t>(::GetTickCount64()); }

sm::PointI to_pi(POINT p) { return sm::PointI{p.x, p.y}; }
sm::RectI to_ri(const RECT& r) {
  return sm::RectI{r.left, r.top, static_cast<int>(r.right - r.left),
                   static_cast<int>(r.bottom - r.top)};
}
RECT to_rect(const sm::RectI& r) { return RECT{r.x, r.y, r.right(), r.bottom()}; }

float dpi_scale() {
  // 画布模式没有快照（tiles 为空），用主屏 DPI 兜底：工具条尺寸不能是 96 的固定值，
  // 否则 150% 缩放的屏上整条工具栏会小一号，和普通截图看起来不是同一个程序。
  if (g.canvas_mode) {
    HDC dc = ::GetDC(nullptr);
    const int dpi = dc != nullptr ? ::GetDeviceCaps(dc, LOGPIXELSX) : 96;
    if (dc != nullptr) ::ReleaseDC(nullptr, dc);
    return dpi > 0 ? static_cast<float>(dpi) / 96.0f : 1.0f;
  }
  // 覆盖层铺满虚屏，可能横跨不同缩放的屏；这里用「光标所在屏」的缩放，
  // 保证工具栏与手柄在当前屏幕上手感正确（跨屏拖框时会有轻微变化，可接受）。
  const HMONITOR mon = ::MonitorFromPoint(g.cursor, MONITOR_DEFAULTTONEAREST);
  if (mon != nullptr) {
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (::GetMonitorInfoW(mon, &mi)) {
      for (const screenshot::MonitorTile& tile : g.snap.tiles) {
        if (tile.rc.left == mi.rcMonitor.left && tile.rc.top == mi.rcMonitor.top) {
          return tile.scale > 0.0f ? tile.scale : 1.0f;
        }
      }
    }
  }
  return 1.0f;
}

int scaled(int value) { return static_cast<int>(std::lround(value * dpi_scale())); }

// 浮点版：圆角半径 / 线宽这类参数是 float，直接传 scaled() 会触发 C4244
// （/W4 下本工程不允许新告警 —— 告警一多，真正的隐患就没人看了）。
float scaled_f(int value) { return static_cast<float>(scaled(value)); }

const Palette& pal() {
  if (g.opt.theme == 1) return Palette::light();
  if (g.opt.theme == 2) return Palette::dark();
  return current_palette();
}

RECT screen_rect() {
  if (g.canvas_mode) return g.canvas_screen;
  return RECT{g.snap.vx, g.snap.vy, g.snap.vx + g.snap.vw, g.snap.vy + g.snap.vh};
}

// 标注文档：画布模式用会话持有的那份（返回继续拼接后撤销栈与标注都还在），
// 普通截图用自己这份。所有读写标注的地方都必须走它，别再直接碰 g.doc。
am::Doc& doc() { return g.doc_ext != nullptr ? *g.doc_ext : g.doc; }

// 可标注范围（画布坐标）：画布模式是整张长图，普通截图是选区。
// 用它替换 clamp_to_selection 的第二参数，长图上的标注才不会在滚动后被截断。
RECT active_rect() {
  if (g.canvas_mode) return RECT{0, 0, g.canvas_w, g.canvas_h};
  return g.sel;
}

// 客户区点 → 工作坐标（普通截图 = 虚屏坐标，画布模式 = 画布坐标）。
sm::PointI to_pt(POINT client) {
  if (!g.canvas_mode) return sm::PointI{client.x + g.snap.vx, client.y + g.snap.vy};
  const cv::PointI p = cv::canvas_at(g.view, cv::PointI{client.x, client.y});
  return sm::PointI{p.x, p.y};
}

// 工作坐标 → 客户区点（文字输入框定位用；普通截图要减虚屏原点）。
sm::PointI to_client(sm::PointI pt) {
  if (!g.canvas_mode) return sm::PointI{pt.x - g.snap.vx, pt.y - g.snap.vy};
  const cv::PointI p = cv::screen_at(g.view, cv::PointI{pt.x, pt.y});
  return sm::PointI{p.x, p.y};
}

// 画布上某一像素（取色 / 文字输入框配色用）。越界给中灰，不让调用方处理空指针。
uint32_t canvas_pixel(int x, int y) {
  if (g.canvas_px == nullptr || x < 0 || y < 0 || x >= g.canvas_w || y >= g.canvas_h) {
    return 0xFF808080u;
  }
  const uint32_t* row = reinterpret_cast<const uint32_t*>(
      g.canvas_px + static_cast<std::size_t>(y) * static_cast<std::size_t>(g.canvas_pitch));
  return row[x];
}

// 画布模式的 RenderContext：取样源就是长图本身（马赛克 / 放大标注要落在长图上，
// 而不是已经滚走的屏幕快照）。
screenshot::RenderContext canvas_context(int origin_x, int origin_y) {
  screenshot::RenderContext rc;
  rc.desktop = g.canvas_px;
  rc.desktop_pitch = g.canvas_pitch;
  rc.vx = origin_x;
  rc.vy = origin_y;
  rc.vw = g.canvas_w;
  rc.vh = g.canvas_h;
  rc.dpi = 96;
  return rc;
}

RECT current_selection() {
  if (g.dragging_sel) {
    const sm::RectI r = sm::normalize(g.drag_start, sm::PointI{g.cursor.x, g.cursor.y});
    return RECT{r.x, r.y, r.right(), r.bottom()};
  }
  return g.sel;
}

bool sel_valid(const RECT& r) { return r.right > r.left && r.bottom > r.top; }

// 拖拽期快路径是否生效（3.35.6）：只有「普通截图 + 拖框 / 拖手柄 / 平移选区」才走。
// 画布模式（长图标注）与标注绘制不涉及整屏快照重采样，不需要也不能走这条路径。
bool drag_fast_active() {
  return !g.canvas_mode && !g.snap.empty() &&
         (g.dragging_sel || g.drag_handle != sm::Handle::None || g.moving_sel);
}

// 拖拽期的脏区（3.35.6）：旧选区 ∪ 新选区，外扩一档盖住手柄与尺寸标签。
// 整窗 InvalidateRect 在 4K 下每帧都要系统重算整窗裁剪；脏区只重画「选区新旧两处」，
// BitBlt + 少量几何的局部重绘 —— 这是「跟手」的另一半（另一半是下面 paint 的快路径）。
void invalidate_drag_region(const RECT& old_sel, const RECT& new_sel) {
  if (g.hwnd == nullptr) return;
  const RECT v = screen_rect();
  const int cw = v.right - v.left;
  const int ch = v.bottom - v.top;
  const sm::RectI a{old_sel.left - v.left, old_sel.top - v.top, old_sel.right - old_sel.left,
                    old_sel.bottom - old_sel.top};
  const sm::RectI b{new_sel.left - v.left, new_sel.top - v.top, new_sel.right - new_sel.left,
                    new_sel.bottom - new_sel.top};
  sm::RectI dirty = sm::inflate(sm::rect_union(a, b), scaled(40));
  dirty.x = std::max(dirty.x, 0);
  dirty.y = std::max(dirty.y, 0);
  dirty.w = std::min(dirty.right(), cw) - dirty.x;
  dirty.h = std::min(dirty.bottom(), ch) - dirty.y;
  if (dirty.w <= 0 || dirty.h <= 0) return;
  RECT r{dirty.x, dirty.y, dirty.right(), dirty.bottom()};
  ::InvalidateRect(g.hwnd, &r, FALSE);
}

screenshot::RenderContext render_context() {
  screenshot::RenderContext rc;
  rc.desktop = g.snap.bits;
  rc.desktop_pitch = g.snap.pitch;
  rc.vx = g.snap.vx;
  rc.vy = g.snap.vy;
  rc.vw = g.snap.vw;
  rc.vh = g.snap.vh;
  rc.dpi = 96;
  return rc;
}

void invalidate() {
  if (g.hwnd != nullptr) ::InvalidateRect(g.hwnd, nullptr, FALSE);
}

void show_toast(const std::string& text, bool error_like) {
  g.toast = text;
  g.toast_error = error_like;
  g.toast_until = now_ms() + 1800;
  if (g.hwnd != nullptr) ::SetTimer(g.hwnd, kIdleTimer, kIdleTimerMs, nullptr);
  invalidate();
}

void select_candidate(int index) {
  if (g.chain.empty()) return;
  const int n = static_cast<int>(g.chain.size());
  g.chain_index = ((index % n) + n) % n;
  g.sel = g.chain[static_cast<std::size_t>(g.chain_index)].rc;
  g.editing = false;
  invalidate();
}

// ───────────────────────── 工具栏布局 ─────────────────────────

struct ToolItem {
  RectF rect;
  Cmd cmd = CMD_NONE;
};

struct ToolbarLayout {
  RECT bar{};
  std::vector<ToolItem> items;
  bool valid = false;
};

namespace tcfg = gui::shot_toolbar_config;

// 工具项在 ItemId 中的序号（Rect..Lens 对应 Tool 0..10）；非工具返回 -1。
int tool_index_of(tcfg::ItemId id) {
  const int v = static_cast<int>(id);
  if (v >= static_cast<int>(tcfg::ItemId::Rect) && v <= static_cast<int>(tcfg::ItemId::Lens)) {
    return v - 1;
  }
  return -1;
}

// ItemId → 覆盖层 slot（-1 表示 section，展开成多格）。
int slot_of_item(tcfg::ItemId id) {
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
  const int t = tool_index_of(id);
  if (t >= 0) return kOverlaySlotToolFirst + t;
  return -1;
}

// 当前工具条场景：贴图编辑走 PinEdit（隐藏「贴图」按钮、追加裁切/完成）。
tcfg::BarScope current_scope() {
  return g.pin_edit_mode ? tcfg::BarScope::PinEdit : tcfg::BarScope::Overlay;
}

bool item_shown(const tcfg::Item& it) {
  return it.visible && tcfg::is_applicable(it.id, current_scope());
}

// 类目（插分隔线用）：0 工具 / 1 色板 / 2 线宽 / 3 动作。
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

// 纯几何：绘制与命中都用它，因此「画在哪就能点哪」不需要第二份坐标。
// 次序 / 显隐完全来自 g.opt.toolbar（3.42.0），不再写死。
ToolbarLayout layout_toolbar() {
  ToolbarLayout out;
  const RECT sel = g.sel;
  // 画布模式没有选区（整张长图都是可标注区域），工具栏贴屏幕底部居中。
  if (!g.canvas_mode && !sel_valid(sel)) return out;

  int btn = scaled(30);
  int gap = scaled(2);
  int pad = scaled(8);
  int sep = scaled(9);
  int color_w = scaled(20);
  int thick_w = scaled(56);  // 线宽数字框（比原来的小圆点宽，能显示「64 px」）

  // 宽度**必须与下面填格子的循环逐段同构**（曾经的教训：手算漏掉每格后的 gap，
  // 卡片比内容窄，最后一个按钮露在卡片外）。这里测量与摆放共用同一趟遍历。
  auto measure = [&](int bs, int gp, int pd, int sp, int cw, int tw) {
    int x = pd;
    int prev = -1;
    for (const tcfg::Item& it : g.opt.toolbar.items) {
      if (!item_shown(it)) continue;
      const int cat = item_category(it.id);
      if (prev != -1 && cat != prev) x += (sp - gp);
      prev = cat;
      if (it.id == tcfg::ItemId::Colors) {
        x += kOverlaySlotColorCount * (cw + gp);
      } else if (it.id == tcfg::ItemId::Thickness) {
        x += tw + gp;  // 线宽是**单个**数字框（不再是 5 个圆点）
      } else {
        x += bs + gp;
      }
    }
    if (g.pin_edit_mode) {  // 裁切 / 完成 两个固定尾巴
      if (prev != -1) x += (sp - gp);
      x += 2 * (bs + gp);
    }
    return x + pd - gp;  // 最后一个格子后的 gap 不属于内容宽度
  };

  int bar_w = measure(btn, gap, pad, sep, color_w, thick_w);
  const RECT screen = screen_rect();
  if (bar_w > screen.right - screen.left - scaled(16)) {
    btn = scaled(24);
    gap = scaled(1);
    color_w = scaled(16);
    thick_w = scaled(44);
    bar_w = measure(btn, gap, pad, sep, color_w, thick_w);
  }
  const int bar_h = btn + pad * 2;
  sm::RectI anchored{};
  if (g.canvas_mode) {
    anchored = sm::RectI{screen.left + ((screen.right - screen.left) - bar_w) / 2,
                         screen.bottom - bar_h - scaled(16), bar_w, bar_h};
  } else {
    const sm::SizeI size{bar_w, bar_h};
    const sm::RectI screen_i{screen.left, screen.top, screen.right - screen.left,
                             screen.bottom - screen.top};
    anchored = sm::anchor_toolbar(
        sm::RectI{sel.left, sel.top, sel.right - sel.left, sel.bottom - sel.top}, size, screen_i,
        scaled(8));
  }
  out.bar = RECT{anchored.x, anchored.y, anchored.right(), anchored.bottom()};

  int x = anchored.x + pad;
  const int y = anchored.y + pad;
  int prev = -1;
  auto add = [&](Cmd cmd, int w) {
    out.items.push_back(ToolItem{RectF(static_cast<float>(x), static_cast<float>(y),
                                       static_cast<float>(w), static_cast<float>(btn)),
                                 cmd});
    x += w + gap;
  };
  for (const tcfg::Item& it : g.opt.toolbar.items) {
    if (!item_shown(it)) continue;
    const int cat = item_category(it.id);
    if (prev != -1 && cat != prev) x += sep - gap;
    prev = cat;
    if (it.id == tcfg::ItemId::Colors) {
      for (int i = 0; i < kOverlaySlotColorCount; ++i) add(overlay_cmd(kOverlaySlotColorFirst + i), color_w);
    } else if (it.id == tcfg::ItemId::Thickness) {
      add(overlay_cmd(kOverlaySlotThicknessFirst), thick_w);
    } else {
      const int s = slot_of_item(it.id);
      if (s >= 0) add(overlay_cmd(s), btn);
    }
  }
  if (g.pin_edit_mode) {
    if (prev != -1) x += sep - gap;
    add(overlay_cmd(kOverlaySlotCrop), btn);
    add(overlay_cmd(kOverlaySlotDone), btn);
  }

  out.valid = true;
  return out;
}

Cmd hit_toolbar(const POINT& client) {
  const ToolbarLayout layout = layout_toolbar();
  // layout.items 用的是「工作坐标」（普通截图 = 虚屏坐标；画布模式 = canvas_screen 坐标），
  // 而调用方传的是客户区坐标 —— 必须加上窗口工作原点再比较。单屏且原点为 0 时两者恰好
  // 相等，曾经因此掩盖了多屏（原点非 0）与贴图就地编辑（窗口不在原点）下点按钮没反应。
  const int ox = g.canvas_mode ? g.canvas_screen.left : g.snap.vx;
  const int oy = g.canvas_mode ? g.canvas_screen.top : g.snap.vy;
  const float wx = static_cast<float>(client.x + ox);
  const float wy = static_cast<float>(client.y + oy);
  for (const ToolItem& item : layout.items) {
    if (item.rect.contains(wx, wy)) return item.cmd;
  }
  return CMD_NONE;
}

// ───────────────────────── 绘制原语 ─────────────────────────

Gdiplus::Color gd(uint32_t argb) {
  return Gdiplus::Color(static_cast<BYTE>((argb >> 24) & 0xFF), static_cast<BYTE>((argb >> 16) & 0xFF),
                        static_cast<BYTE>((argb >> 8) & 0xFF), static_cast<BYTE>(argb & 0xFF));
}

Gdiplus::Color gd(const Color& c, BYTE alpha = 255) {
  return Gdiplus::Color(alpha, c.r, c.g, c.b);
}

Gdiplus::Rect gr(const RectF& r) {
  return Gdiplus::Rect(static_cast<INT>(r.x), static_cast<INT>(r.y), static_cast<INT>(r.w),
                       static_cast<INT>(r.h));
}

void fill(Gdiplus::Graphics& gfx, const RECT& r, const Gdiplus::Color& c) {
  Gdiplus::SolidBrush brush(c);
  gfx.FillRectangle(&brush, Gdiplus::Rect(r.left, r.top, r.right - r.left, r.bottom - r.top));
}

// 工具图标：3.36.0 起统一走 gui/shot_toolbar.cpp（Lucide 开源矢量路径），覆盖层与
// 长截图会话共用同一份实现；这里保留一层转发，调用点无需感知图标来源。
void draw_glyph(Gdiplus::Graphics& gfx, int slot, const RectF& r, const Color& color) {
  // single implementation lives in gui/shot_toolbar.cpp
  shot_toolbar::draw_glyph(&gfx, slot, r, color);
}

// ───────────────────────── 主绘制 ─────────────────────────

void draw_dim(Gdiplus::Graphics& gfx, const RECT& keep) {
  const RECT v = screen_rect();
  const Gdiplus::Color dim(112, 0, 0, 0);
  if (!sel_valid(keep)) {
    fill(gfx, v, dim);
    return;
  }
  fill(gfx, RECT{v.left, v.top, v.right, keep.top}, dim);
  fill(gfx, RECT{v.left, keep.bottom, v.right, v.bottom}, dim);
  fill(gfx, RECT{v.left, keep.top, keep.left, keep.bottom}, dim);
  fill(gfx, RECT{keep.right, keep.top, v.right, keep.bottom}, dim);
}

void draw_desktop_region(Gdiplus::Graphics& gfx, const RECT& region) {
  if (g.snap.empty()) return;
  const int w = region.right - region.left;
  const int h = region.bottom - region.top;
  if (w <= 0 || h <= 0) return;
  Gdiplus::Bitmap desk(g.snap.vw, g.snap.vh, g.snap.pitch, PixelFormat32bppRGB,
                       const_cast<BYTE*>(g.snap.bits));
  if (desk.GetLastStatus() != Gdiplus::Ok) return;
  gfx.DrawImage(&desk, Gdiplus::Rect(region.left, region.top, w, h), region.left - g.snap.vx,
                region.top - g.snap.vy, w, h, Gdiplus::UnitPixel);
}

void draw_selection_frame(Gdiplus::Graphics& gfx, const RECT& sel) {
  const Palette& p = pal();
  Gdiplus::Pen pen(gd(p.accent), 1.0f);
  gfx.DrawRectangle(&pen, Gdiplus::Rect(sel.left, sel.top, static_cast<INT>(sel.right - sel.left) - 1, static_cast<INT>(sel.bottom - sel.top) - 1));

  if (!g.editing) return;
  const int size = scaled(kHandleSize);
  const sm::RectI sel_i{sel.left, sel.top, sel.right - sel.left, sel.bottom - sel.top};
  const auto rects = sm::handle_rects(sel_i, size);
  Gdiplus::SolidBrush brush(gd(p.accent));
  Gdiplus::Pen border(gd(p.bg_mica), 1.0f);
  for (const sm::RectI& hr : rects) {
    gfx.FillRectangle(&brush, hr.x, hr.y, hr.w, hr.h);
    gfx.DrawRectangle(&border, Gdiplus::Rect(hr.x, hr.y, hr.w - 1, hr.h - 1));
  }
}

void draw_selection_label(Gdiplus::Graphics& gfx, const RECT& sel) {
  const Palette& p = pal();
  const std::string text = sm::selection_label(
      sm::RectI{sel.left, sel.top, sel.right - sel.left, sel.bottom - sel.top});
  const int font = 5;
  const float tw = measure_text(text, font);
  const int pad = scaled(6);
  const float w = tw + pad * 2;
  const float h = static_cast<float>(scaled(22));
  float x = static_cast<float>(sel.right) - w;
  float y = static_cast<float>(sel.top) - h - scaled(4);
  if (y < static_cast<float>(g.snap.vy)) y = static_cast<float>(sel.bottom) + scaled(4);
  // 选区贴右边缘时标签会跑出屏幕：夹回来，宁可压住一点点内容也不要看不见。
  x = std::clamp(x, static_cast<float>(g.snap.vx) + 2,
                 static_cast<float>(g.snap.vx + g.snap.vw) - w - 2);
  const RectF box(x, y, w, h);
  fill_rounded_safe(&gfx, box, p.layer, scaled_f(6));
  draw_rounded_stroke(&gfx, box, p.stroke_card, scaled_f(6));
  draw_text(&gfx, text, x + pad, y, font, p.text_primary, true, h);
}

void draw_toolbar(Gdiplus::Graphics& gfx) {
  const ToolbarLayout layout = layout_toolbar();
  if (!layout.valid) return;
  const Palette& p = pal();
  const RectF bar(static_cast<float>(layout.bar.left), static_cast<float>(layout.bar.top),
                  static_cast<float>(layout.bar.right - layout.bar.left),
                  static_cast<float>(layout.bar.bottom - layout.bar.top));
  // 卡片 + 描边（与主窗口的 draw_card 同一套视觉，但这里不透明：工具栏浮在截图内容上，
  // 半透明会让下方的彩色内容影响图标可读性）。
  fill_rounded_safe(&gfx, bar, p.layer, scaled_f(10));
  draw_rounded_stroke(&gfx, bar, p.stroke_card, scaled_f(10));

  for (const ToolItem& item : layout.items) {
    const int slot = overlay_slot_of(static_cast<int>(item.cmd));
    const bool hovered = g.hover == item.cmd;
    const bool active = (slot == kOverlaySlotPointer && g.tool < 0) ||
                        (slot >= kOverlaySlotToolFirst && slot < kOverlaySlotToolFirst + am::kToolCount &&
                         g.tool == slot - kOverlaySlotToolFirst);
    if (active) {
      fill_rounded_safe(&gfx, item.rect, p.accent_subtle, scaled_f(5));
      draw_rounded_stroke(&gfx, item.rect, p.accent, scaled_f(5));
    } else if (hovered) {
      fill_rounded_safe(&gfx, item.rect, p.control_hover, scaled_f(5));
    }

    if (slot >= kOverlaySlotColorFirst && slot < kOverlaySlotColorFirst + kOverlaySlotColorCount) {
      const int index = slot - kOverlaySlotColorFirst;
      const uint32_t c = kOverlayColors[index];
      const RectF dot(item.rect.x + scaled(3), item.rect.y + scaled(7),
                      item.rect.w - scaled(6), item.rect.h - scaled(14));
      Gdiplus::SolidBrush brush(gd(c));
      gfx.FillRectangle(&brush, gr(dot));
      const bool selected = ((g.color >> 16) & 0xFF) == ((c >> 16) & 0xFF) &&
                            ((g.color >> 8) & 0xFF) == ((c >> 8) & 0xFF) &&
                            (g.color & 0xFF) == (c & 0xFF);
      draw_rounded_stroke(&gfx, dot, selected ? p.accent : p.stroke_strong, 3.0f);
      continue;
    }

    if (slot == kOverlaySlotThicknessFirst) {
      // 线宽：单个数字框显示当前像素值（点击可直接输入，[ ] 键 ±1）。
      fill_rounded_safe(&gfx, item.rect, p.control, scaled_f(5));
      draw_rounded_stroke(&gfx, item.rect, p.stroke_strong, scaled_f(5));
      const std::string label = std::to_string(g.thickness) + " px";
      const float tw = measure_text(label, 6);
      draw_text(&gfx, label, item.rect.x + (item.rect.w - tw) * 0.5f, item.rect.y, 6,
                p.text_primary, true, item.rect.h);
      continue;
    }

    const Color fg = active ? p.accent : p.text_primary;
    draw_glyph(gfx, slot, item.rect, fg);
  }
}

// slot → 配置项（用于从配置反查快捷键文案）。
bool item_of_slot(int slot, tcfg::ItemId& out) {
  for (int i = 0; i < tcfg::kItemCount; ++i) {
    const tcfg::ItemId id = static_cast<tcfg::ItemId>(i);
    if (slot_of_item(id) == slot) {
      out = id;
      return true;
    }
  }
  return false;
}

// 工具栏项的快捷键文案：色板 / 线宽是位置语义、关闭是固定 Esc；其余工具与动作来自
// 可配置 chord（3.42.x 恢复到可录制，默认前 9 个工具 Ctrl+1..9、动作 Ctrl+字母）。
std::string shortcut_of_slot(int slot) {
  if (slot >= kOverlaySlotColorFirst && slot < kOverlaySlotColorFirst + kOverlaySlotColorCount) {
    const int n = slot - kOverlaySlotColorFirst + 1;
    return std::to_string(n) + " / Shift+" + std::to_string(n);
  }
  if (slot >= kOverlaySlotThicknessFirst &&
      slot < kOverlaySlotThicknessFirst + kOverlaySlotThicknessCount) {
    return "点击输入 / 滚轮 / ±";
  }
  if (slot == kOverlaySlotClose) return "Esc / 右键";
  tcfg::ItemId id;
  if (item_of_slot(slot, id)) {
    const int idx = tcfg::index_of(g.opt.toolbar, id);
    if (idx >= 0) {
      const std::string label =
          tcfg::chord_label(g.opt.toolbar.items[static_cast<std::size_t>(idx)].shortcut);
      if (!label.empty()) return label;
    }
  }
  return std::string();
}

std::string name_of_slot(int slot) {
  if (slot == kOverlaySlotPointer) return "移动选区 / 选中标注";
  if (slot >= kOverlaySlotToolFirst && slot < kOverlaySlotToolFirst + am::kToolCount) {
    return am::tool_label(static_cast<am::Tool>(slot - kOverlaySlotToolFirst));
  }
  if (slot >= kOverlaySlotColorFirst && slot < kOverlaySlotColorFirst + kOverlaySlotColorCount) {
    return "标注颜色";
  }
  if (slot >= kOverlaySlotThicknessFirst &&
      slot < kOverlaySlotThicknessFirst + kOverlaySlotThicknessCount) {
    return "线宽";
  }
  switch (slot) {
    case kOverlaySlotUndo:
      return "撤销";
    case kOverlaySlotRedo:
      return "重做";
    case kOverlaySlotClear:
      return "清空标注";
    case kOverlaySlotCopy:
      return "复制到剪贴板";
    case kOverlaySlotSave:
      return "另存为文件";
    case kOverlaySlotPin:
      return "贴到屏幕上";
    case kOverlaySlotClose:
      return "关闭截图";
    case kOverlaySlotCrop:
      return "裁切";
    case kOverlaySlotDone:
      return "完成（写回贴图）";
    case kOverlaySlotCropApply:
      return "应用裁切";
    case kOverlaySlotCropCancel:
      return "取消裁切";
    default:
      return std::string();
  }
}

// 悬停工具栏按钮时在它上方显示「名称 · 快捷键」。
//
// 为什么要它：快捷键是**固定表**（见 on_key_down），没有它的话用户根本不知道有哪些键 ——
// 工具栏上只有图标，快捷键等于藏起来了。提示条与按钮同宽居中，贴着工具条上沿 4px。
void draw_toolbar_tip(Gdiplus::Graphics& gfx) {
  if ((!g.editing && !g.canvas_mode) || g.hover == CMD_NONE) return;
  const ToolbarLayout layout = layout_toolbar();
  if (!layout.valid) return;
  const RectF* target = nullptr;
  for (const ToolItem& item : layout.items) {
    if (item.cmd == g.hover) {
      target = &item.rect;
      break;
    }
  }
  if (target == nullptr) return;

  const int slot = overlay_slot_of(static_cast<int>(g.hover));
  const std::string name = name_of_slot(slot);
  if (name.empty()) return;
  const std::string key = shortcut_of_slot(slot);
  const std::string text = key.empty() ? name : (name + "  " + key);

  const Palette& p = pal();
  const int font = 5;
  const float tw = measure_text(text, font);
  const float w = tw + scaled_f(16);
  const float h = static_cast<float>(scaled(22));
  const RECT v = screen_rect();
  float x = target->x + target->w / 2 - w / 2;
  float y = static_cast<float>(layout.bar.top) - h - scaled_f(4);
  if (y < static_cast<float>(v.top) + 2) y = static_cast<float>(layout.bar.bottom) + scaled_f(4);
  x = std::clamp(x, static_cast<float>(v.left) + 2,
                 static_cast<float>(v.right) - w - 2);
  const RectF box(x, y, w, h);
  fill_rounded_safe(&gfx, box, p.layer, scaled_f(6));
  draw_rounded_stroke(&gfx, box, p.stroke_card, scaled_f(6));
  draw_text(&gfx, text, x + scaled_f(8), y, font, p.text_primary, true, h);
}

void draw_magnifier(Gdiplus::Graphics& gfx) {
  // 画布模式不弹取色放大镜：它的取样源是屏幕快照（g.snap），而长图上看到的不是屏幕，
  // 取到的色会是「长图外面那块桌面」的颜色，比不显示更误导。要看细节用「放大标注」工具。
  if (!g.cursor_inside || g.editing || g.canvas_mode) return;
  // 光标落在工具栏上时不弹放大镜（那会挡住要点的按钮）。
  // 两边都是虚屏坐标（bar 来自 layout_toolbar，cursor 来自 on_mouse_move 的换算），
  // 不要再减 vx/vy —— 减了在原点非 0 的多屏布局上会判断到别的屏上去。
  const RECT bar = layout_toolbar().bar;
  if (PtInRect(&bar, POINT{g.cursor.x, g.cursor.y})) return;

  const Palette& p = pal();
  const int zoom = scaled(8);
  const int cols = kMagnifierCols;
  const int rows = kMagnifierRows;
  const int img_w = cols * zoom;
  const int img_h = rows * zoom;
  const int pad = scaled(8);
  const int color_row = scaled(26);
  const int card_w = img_w + pad * 2;
  const int card_h = img_h + pad * 2 + color_row;

  const RECT v = screen_rect();
  int x = g.cursor.x + scaled(22);
  int y = g.cursor.y + scaled(22);
  if (x + card_w > v.right) x = g.cursor.x - card_w - scaled(22);
  if (y + card_h > v.bottom) y = g.cursor.y - card_h - scaled(22);
  x = std::max(x, static_cast<int>(v.left) + 2);
  y = std::max(y, static_cast<int>(v.top) + 2);

  const RectF card(static_cast<float>(x), static_cast<float>(y), static_cast<float>(card_w),
                   static_cast<float>(card_h));
  fill_rounded_safe(&gfx, card, p.layer, scaled_f(8));
  draw_rounded_stroke(&gfx, card, p.stroke_card, scaled_f(8));

  const RECT src = [&]() {
    const sm::RectI sample = sm::magnifier_source(
        sm::PointI{g.cursor.x, g.cursor.y}, cols, rows,
        sm::RectI{v.left, v.top, v.right - v.left, v.bottom - v.top});
    return RECT{sample.x, sample.y, sample.right(), sample.bottom()};
  }();

  if (!g.snap.empty()) {
    Gdiplus::Bitmap desk(g.snap.vw, g.snap.vh, g.snap.pitch, PixelFormat32bppRGB,
                         const_cast<BYTE*>(g.snap.bits));
    if (desk.GetLastStatus() == Gdiplus::Ok) {
      gfx.SetInterpolationMode(Gdiplus::InterpolationModeNearestNeighbor);
      gfx.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
      gfx.DrawImage(&desk, Gdiplus::Rect(x + pad, y + pad, img_w, img_h), src.left - g.snap.vx,
                    src.top - g.snap.vy, cols, rows, Gdiplus::UnitPixel);
    }
  }

  // 十字准星：放大镜看的是光标周围，没有准星就分不清中心那个像素是哪一格。
  {
    Gdiplus::Pen cross(gd(p.accent, 160), 1.0f);
    const float cxp = static_cast<float>(x + pad + img_w / 2);
    const float cyp = static_cast<float>(y + pad + img_h / 2);
    gfx.DrawLine(&cross, cxp, static_cast<float>(y + pad), cxp,
                 static_cast<float>(y + pad + img_h));
    gfx.DrawLine(&cross, static_cast<float>(x + pad), cyp,
                 static_cast<float>(x + pad + img_w), cyp);
  }

  const uint32_t px = screenshot::pixel_at(g.snap, g.cursor.x, g.cursor.y);
  const std::string hex = sm::hex_label(px);
  const std::string rgb = sm::rgb_label(px);
  Gdiplus::SolidBrush swatch(gd(0xFF000000u | px));
  const float sy = static_cast<float>(y + pad + img_h + scaled(4));
  gfx.FillRectangle(&swatch, static_cast<float>(x + pad), sy, static_cast<float>(scaled(18)),
                    static_cast<float>(scaled(18)));
  draw_text(&gfx, hex, static_cast<float>(x + pad + scaled(24)), sy, 6, p.text_primary, false, 0);
  draw_text(&gfx, rgb, static_cast<float>(x + pad + scaled(24)),
            sy + static_cast<float>(scaled(12)), 5, p.text_secondary, false, 0);
}

void draw_hint(Gdiplus::Graphics& gfx) {
  const Palette& p = pal();
  std::string text;
  if (g.pin_edit_mode) {
    text = "滚轮 / Ctrl+滚轮缩放 · 中键/空格平移 · 拖标注可移动 · Enter 完成 · Esc 取消";
  } else if (g.canvas_mode) {
    // 长图编辑的手势与普通截图完全不同，必须明写出来 —— 用户第一次进到这里时
    // 屏幕上是「一张不像截图的长图 + 一条工具栏」，不写就不知道能滚/能缩。
    text = "滚轮滚动 · Ctrl+滚轮缩放 · 中键/空格拖动平移 · 拖标注可移动 · Enter 复制 · Esc 返回";
  } else if (!g.editing) {
    text = "拖拽选择区域 · 滚轮切换窗口/控件 · 单击选中高亮 · 方向键微调 · Esc 取消";
  } else {
    // 3.23.1：工具栏每个按钮都有固定快捷键，悬停即可看到（见 draw_toolbar_tip）。
    text = "拖动标注可移动 · Delete 删除 · Ctrl+Z 撤销 · Enter 复制 · Esc 退出 · 悬停按钮看快捷键";
  }
  const float tw = measure_text(text, 5);
  const float w = tw + scaled(20);
  const float h = static_cast<float>(scaled(26));
  const RECT v = screen_rect();
  const float x = static_cast<float>(v.left) + (static_cast<float>(v.right - v.left) - w) / 2;
  float y = static_cast<float>(v.bottom) - h - scaled(18);
  if (g.editing && sel_valid(g.sel)) {
    // 避免压住选区（选区在屏幕下半部分时把提示挪到顶部）
    if (static_cast<float>(g.sel.bottom) > y - scaled(10)) {
      y = static_cast<float>(v.top) + scaled(18);
    }
  }
  const RectF box(x, y, w, h);
  fill_rounded_safe(&gfx, box, p.layer, h / 2);
  draw_rounded_stroke(&gfx, box, p.stroke_card, h / 2);
  draw_text(&gfx, text, x + scaled(10), y, 5, p.text_secondary, true, h);
}

void draw_toast(Gdiplus::Graphics& gfx) {
  if (g.toast.empty() || now_ms() > g.toast_until) return;
  const Palette& p = pal();
  const Color fg = g.toast_error ? p.danger : p.text_primary;
  const float tw = measure_text(g.toast, 5);
  const float w = tw + scaled(24);
  const float h = static_cast<float>(scaled(30));
  const RECT v = screen_rect();
  const float x = static_cast<float>(v.right - v.left) / 2 + static_cast<float>(v.left) - w / 2;
  const float y = static_cast<float>(v.top) + scaled(24);
  const RectF box(x, y, w, h);
  fill_rounded_safe(&gfx, box, p.layer, scaled_f(8));
  draw_rounded_stroke(&gfx, box, p.stroke_card, scaled_f(8));
  draw_text(&gfx, g.toast, x + scaled(12), y, 5, fg, true, h);
}

// 画布模式的底图 + 标注。调用前 render 已经平移过虚屏原点，所以这里都按虚屏坐标写。
//
// 只重采样**可见源矩形**：整张长图最多 160MB（kMaxPixels * 4），每个 WM_MOUSEMOVE 都
// 全图重采样一次会让滚动掉到个位数帧率；而且 GDI+ 对超大 Bitmap 的插值本身也慢。
void draw_canvas_view(Gdiplus::Graphics& gfx) {
  const RECT v = g.canvas_screen;
  // 长图比窗口窄时露出的部分用深灰：既不是黑（会被当成未加载），也不像内容。
  fill(gfx, v, Gdiplus::Color(255, 32, 32, 32));
  if (g.canvas_px == nullptr || g.canvas_w <= 0 || g.canvas_h <= 0) return;

  const cv::RectI src = cv::visible_src(g.view);
  if (src.w > 0 && src.h > 0) {
    Gdiplus::Bitmap bmp(g.canvas_w, g.canvas_h, g.canvas_pitch, PixelFormat32bppRGB,
                        const_cast<BYTE*>(g.canvas_px));
    if (bmp.GetLastStatus() == Gdiplus::Ok) {
      const cv::PointI p0 = cv::screen_at(g.view, cv::PointI{src.x, src.y});
      const cv::PointI p1 = cv::screen_at(g.view, cv::PointI{src.x + src.w, src.y + src.h});
      // 放大用最近邻（像素边界清楚，好对位），缩小用双线性（避免细线摩尔纹）。
      gfx.SetInterpolationMode(g.view.zoom >= 1.0
                                   ? Gdiplus::InterpolationModeNearestNeighbor
                                   : Gdiplus::InterpolationModeHighQualityBilinear);
      gfx.DrawImage(&bmp,
                    Gdiplus::Rect(v.left + p0.x, v.top + p0.y, p1.x - p0.x, p1.y - p0.y), src.x,
                    src.y, src.w, src.h, Gdiplus::UnitPixel);
      gfx.SetInterpolationMode(Gdiplus::InterpolationModeDefault);
    }
  }

  // 标注的变换用显式矩阵写死：客户区 = (canvas - pan) * zoom。
  // SetTransform 会**替换**掉 render 开头那次 TranslateTransform(-vx,-vy)，所以这里
  // 必须直接输出客户区坐标（不含虚屏原点）—— 加上 v.left 在单屏（原点 0）看不出来，
  // 副屏摆在左边时整幅标注会偏出去一个屏宽。
  // 也不要用 Scale/Translate 链式调用：GDI+ 的变换是 prepend（新变换乘在左边），
  // 顺序写反就是「标注与底图差一个缩放倍数」，而 1:1 时这个错完全看不出来。
  const Gdiplus::Matrix m(
      static_cast<Gdiplus::REAL>(g.view.zoom), 0.0f, 0.0f, static_cast<Gdiplus::REAL>(g.view.zoom),
      -static_cast<Gdiplus::REAL>(g.view.pan_x) * static_cast<Gdiplus::REAL>(g.view.zoom),
      -static_cast<Gdiplus::REAL>(g.view.pan_y) * static_cast<Gdiplus::REAL>(g.view.zoom));
  const Gdiplus::GraphicsState st = gfx.Save();
  gfx.SetTransform(&m);
  const screenshot::RenderContext rc = canvas_context(0, 0);
  const std::vector<am::Shape>& shapes = doc().shapes();
  for (std::size_t i = 0; i < shapes.size(); ++i) {
    screenshot::draw_shape(&gfx, rc, shapes[i], doc().selected() == static_cast<int>(i));
  }
  if (g.drawing) {
    screenshot::draw_shape(&gfx, rc, g.draft, am::draft_needs_outline(g.draft.tool));
  }
  gfx.Restore(st);
}

void draw_crop_overlay(Gdiplus::Graphics& gfx);

void render(Gdiplus::Graphics& gfx) {
  gfx.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
  // 全部绘制都用**虚屏坐标**书写（选区、标注、工具条都以虚屏为准），而位图的 (0,0) 是虚屏
  // 左上角。副屏在左 / 上时虚屏原点是负数，不在这里平移一次，整幅画面就会偏出去
  // （单屏原点为 0 时看不出来，副屏一插到主屏左边立刻错位）。
  const int origin_x = g.canvas_mode ? g.canvas_screen.left : g.snap.vx;
  const int origin_y = g.canvas_mode ? g.canvas_screen.top : g.snap.vy;
  gfx.TranslateTransform(static_cast<float>(-origin_x), static_cast<float>(-origin_y));
  const RECT v = screen_rect();

  if (g.canvas_mode) {
    draw_canvas_view(gfx);
    draw_crop_overlay(gfx);
    if (g.crop_mode) {
      const Palette& p = pal();
      draw_text(&gfx, "拖动框选裁切范围 · Enter 应用 · Esc 取消",
                static_cast<float>(g.canvas_screen.left + scaled(16)),
                static_cast<float>(g.canvas_screen.bottom - scaled(40)), 5, p.text_primary, true,
                scaled_f(22));
    }
    draw_toolbar(gfx);
    draw_toolbar_tip(gfx);
    if (!g.pin_edit_mode) draw_hint(gfx);
    draw_toast(gfx);
    return;
  }

  draw_desktop_region(gfx, v);

  const RECT sel = current_selection();
  const bool has_sel = sel_valid(sel);

  // 非编辑阶段：待选中的候选高亮比「已选中」弱一档（虚线），避免误以为已经选定。
  RECT dim_keep = sel;
  if (!g.editing && g.chain.empty()) dim_keep = RECT{0, 0, 0, 0};
  draw_dim(gfx, dim_keep);

  if (has_sel) {
    draw_desktop_region(gfx, sel);
    const screenshot::RenderContext rc = render_context();
    const std::vector<am::Shape>& shapes = doc().shapes();
    for (std::size_t i = 0; i < shapes.size(); ++i) {
      const bool selected = g.editing && doc().selected() == static_cast<int>(i);
      screenshot::draw_shape(&gfx, rc, shapes[i], selected);
    }
    if (g.drawing) {
      screenshot::draw_shape(&gfx, rc, g.draft, am::draft_needs_outline(g.draft.tool));
    }
    draw_selection_frame(gfx, sel);
    draw_selection_label(gfx, sel);
  } else if (!g.chain.empty()) {
    const screenshot::snap::Candidate& c = g.chain[static_cast<std::size_t>(g.chain_index)];
    Gdiplus::Pen pen(gd(pal().accent), 2.0f);
    gfx.DrawRectangle(&pen, Gdiplus::Rect(c.rc.left, c.rc.top, static_cast<INT>(c.rc.right - c.rc.left) - 1, static_cast<INT>(c.rc.bottom - c.rc.top) - 1));
  }

  if (g.editing && has_sel) {
    draw_toolbar(gfx);
    draw_toolbar_tip(gfx);
  }
  draw_magnifier(gfx);
  draw_hint(gfx);
  draw_toast(gfx);
}

void release_backbuffer() {
  // 换回 DC 最初的位图。重新选入 mem_bmp 再 DeleteObject 仍然会删到选中对象。
  if (g.mem_dc != nullptr) {
    if (g.mem_old != nullptr) ::SelectObject(g.mem_dc, g.mem_old);
    ::DeleteDC(g.mem_dc);
    g.mem_dc = nullptr;
  }
  if (g.mem_bmp != nullptr) ::DeleteObject(g.mem_bmp);
  g.mem_bmp = nullptr;
  g.mem_old = nullptr;
  g.mem_w = 0;
  g.mem_h = 0;
}

void ensure_backbuffer(HDC hdc, int w, int h) {
  if (g.mem_dc != nullptr && w <= g.mem_w && h <= g.mem_h) return;
  release_backbuffer();
  g.mem_dc = ::CreateCompatibleDC(hdc);
  if (g.mem_dc == nullptr) return;
  g.mem_bmp = ::CreateCompatibleBitmap(hdc, w, h);
  const auto old = g.mem_bmp != nullptr ? ::SelectObject(g.mem_dc, g.mem_bmp) : nullptr;
  if (old == nullptr || old == HGDI_ERROR) {
    release_backbuffer();
    return;
  }
  g.mem_old = old;
  g.mem_w = w;
  g.mem_h = h;
}

// 拖拽期的快路径（3.35.6）：普通路径每帧用 GDI+ DrawImage 把整张虚屏快照重画一遍，
// 4K 双屏下单帧 30~60ms —— 用户看到的是「框选慢半拍、不跟手」。拖拽期底图改走 GDI
// BitBlt 直拷（快一个数量级），GDI+ 只画暗幕、选区框、手柄、标签这些几何量小的件。
// 与 Tools3000 的「缓存位图 + 分层窗口直绘」同一思路：底图不动，只动选区。
// 快照的 mem_dc 本身就是 DIB section（capture.h），BitBlt 即是最快的拷贝路径。
//
// 3.35.7 教训：**必须画到后备缓冲再 BitBlt 上屏**。第一版直接画窗口 DC —— GDI+
// 有自己的内部缓冲，直接 Flush 到 BeginPaint 的 DC 与系统合成都不同步，用户实测
// 「一拉框就闪」。放大镜同样不画：它的位置随光标每帧变，脏区失效不含旧位置，
// 拖动中就是一条拖尾。
void paint_drag_fast(HDC hdc, int w, int h) {
  ensure_backbuffer(hdc, w, h);
  if (g.mem_dc == nullptr) return;
  if (g.snap.mem_dc != nullptr) {
    ::BitBlt(g.mem_dc, 0, 0, w, h, g.snap.mem_dc, 0, 0, SRCCOPY);
  }
  Gdiplus::Graphics gfx(g.mem_dc);
  gfx.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
  const RECT sel = current_selection();
  draw_dim(gfx, sel_valid(sel) ? sel : RECT{0, 0, 0, 0});
  if (sel_valid(sel)) {
    draw_selection_frame(gfx, sel);
    draw_selection_label(gfx, sel);
  }
}

void paint(HWND hwnd) {
  PAINTSTRUCT ps{};
  HDC hdc = ::BeginPaint(hwnd, &ps);
  RECT rc{};
  ::GetClientRect(hwnd, &rc);
  const int w = rc.right - rc.left;
  const int h = rc.bottom - rc.top;
  if (w <= 0 || h <= 0) {
    ::EndPaint(hwnd, &ps);
    return;
  }
  if (drag_fast_active()) {
    paint_drag_fast(hdc, w, h);
    // 后备缓冲可能创建失败（paint_drag_fast 里已判空返回），这里再判一次：
    // 直接 BitBlt(nullptr) 只会让这一帧空着，不该顺手把 DC 用坏。
    if (g.mem_dc != nullptr) ::BitBlt(hdc, 0, 0, w, h, g.mem_dc, 0, 0, SRCCOPY);
  } else {
    ensure_backbuffer(hdc, w, h);
    if (g.mem_dc == nullptr) {
      ::EndPaint(hwnd, &ps);
      return;
    }
    {
      Gdiplus::Graphics gfx(g.mem_dc);
      render(gfx);
    }
    ::BitBlt(hdc, 0, 0, w, h, g.mem_dc, 0, 0, SRCCOPY);
  }
  ::EndPaint(hwnd, &ps);
  g.last_paint_ms = now_ms();
}

// ───────────────────────── 文字输入 ─────────────────────────

// 原生 EDIT 用的 HFONT：按 DPI 缩放后的消息字体。
// 为什么不用 DEFAULT_GUI_FONT：它是 96 DPI 的固定字号，在 150% / 200% 屏上与小一号的
// 截图内容放在一起会显得「字比框小」，也与工具栏文字不成比例。缓存一份即可（只在
// 字号变化时重建），退出时由 release_edit_font 释放。
HFONT edit_hfont(int px) {
  static HFONT cached = nullptr;
  static int cached_px = 0;
  if (px <= 0) {  // 释放（退出清理用）
    if (cached != nullptr) {
      ::DeleteObject(cached);
      cached = nullptr;
      cached_px = 0;
    }
    return nullptr;
  }
  if (cached != nullptr && cached_px == px) return cached;
  NONCLIENTMETRICSW ncm{};
  ncm.cbSize = sizeof(ncm);
  if (!::SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0)) return nullptr;
  LOGFONTW lf = ncm.lfMessageFont;
  lf.lfHeight = -px;
  lf.lfQuality = CLEARTYPE_QUALITY;
  if (cached != nullptr) ::DeleteObject(cached);
  cached = ::CreateFontIndirectW(&lf);
  cached_px = px;
  return cached;
}

void commit_text(bool keep);

LRESULT CALLBACK edit_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
  if (msg == WM_KEYDOWN) {
    if (wParam == VK_RETURN) {
      commit_text(true);
      return 0;
    }
    if (wParam == VK_ESCAPE) {
      commit_text(false);
      return 0;
    }
  }
  if (msg == WM_KILLFOCUS) {
    // 点别处即提交：这是截图工具里最符合直觉的行为（sniplite 同款）。
    commit_text(true);
    return 0;
  }
  if (g.edit_old_proc != nullptr) return ::CallWindowProcW(g.edit_old_proc, hwnd, msg, wParam, lParam);
  return ::DefWindowProcW(hwnd, msg, wParam, lParam);
}

void destroy_edit() {
  if (g.edit != nullptr) {
    HWND hwnd = g.edit;
    g.edit = nullptr;  // 先清，避免 WM_KILLFOCUS 里再次进入 commit
    ::DestroyWindow(hwnd);
  }
  g.text_shape = -1;
  g.edit_numeric = false;
  g.edit_old_proc = nullptr;
  if (g.text_bg_brush != nullptr) {
    ::DeleteObject(g.text_bg_brush);
    g.text_bg_brush = nullptr;
  }
  if (g.hwnd != nullptr) ::SetFocus(g.hwnd);
}

void commit_text(bool keep) {
  if (g.edit == nullptr) return;
  wchar_t buf[1024] = {0};
  const int len = ::GetWindowTextW(g.edit, buf, static_cast<int>(sizeof(buf) / sizeof(buf[0])));
  const HWND edit = g.edit;
  const bool numeric = g.edit_numeric;
  g.edit = nullptr;
  g.edit_numeric = false;
  ::DestroyWindow(edit);
  g.edit_old_proc = nullptr;

  if (numeric) {
    // 线宽数字框：把输入解析成整数（1..64），不产生文字标注。
    if (keep && len > 0) {
      int v = 0;
      for (const wchar_t* q = buf; *q >= L'0' && *q <= L'9'; ++q) {
        v = v * 10 + static_cast<int>(*q - L'0');
        if (v > 9999) break;
      }
      g.thickness = std::clamp(v, kThicknessMin, kThicknessMax);
      if (doc().selected() >= 0) {
        am::Shape shape = *doc().at(doc().selected());
        shape.thickness = g.thickness;
        doc().replace(doc().selected(), shape);
      }
    }
    if (g.hwnd != nullptr) ::SetFocus(g.hwnd);
    invalidate();
    return;
  }

  if (keep && len > 0) {
    am::Shape shape;
    bool editing_existing = false;
    if (g.text_shape >= 0) {
      const am::Shape* existing = doc().at(g.text_shape);
      if (existing != nullptr) {
        shape = *existing;
        editing_existing = true;
      }
    }
    shape.tool = am::Tool::Text;
    shape.text.assign(buf, static_cast<std::size_t>(len));
    shape.argb = g.color;
    shape.thickness = g.thickness;
    // 新文字落在**点击处**（虚屏坐标）。第一版只补了 w/h，x/y 留在默认的 0，
    // 于是输入完成后文字全跳到屏幕左上角 —— 正是用户报的那个现象。
    if (!editing_existing) {
      shape.rect.x = g.text_anchor.x;
      shape.rect.y = g.text_anchor.y;
    }
    const std::string utf8 = screenshot::wide_to_utf8(shape.text);
    shape.rect.h = static_cast<int>(std::lround(scaled(22)));
    shape.rect.w = static_cast<int>(std::lround(measure_text(utf8, 2) + scaled(4)));
    if (editing_existing) {
      doc().replace(g.text_shape, shape);
    } else {
      doc().add(shape);
    }
  } else if (g.text_shape >= 0 && doc().at(g.text_shape) != nullptr) {
    // 清空文字等于删除这条标注（否则屏幕上留下一个看不见的空框）。
    doc().remove(g.text_shape);
  }
  g.text_shape = -1;
  if (g.hwnd != nullptr) ::SetFocus(g.hwnd);
  invalidate();
}

void begin_text(const sm::PointI& pt) {
  if (g.edit != nullptr) commit_text(true);
  if (g.hwnd == nullptr) return;
  g.edit_numeric = false;

  // 子窗口用客户区坐标：普通截图要减虚屏原点，画布模式要用 view 正算回去
  //（滚动/缩放后，同一个画布点对应的屏幕位置完全变了）。
  const sm::PointI client = to_client(pt);
  const int x = client.x;
  const int y = client.y;
  g.text_anchor = pt;

  // 编辑框配色：底色取点击处那一像素（输入时几乎「直接写在画面上」），
  // 文字取它的对比色 —— 深色截图上用白字、浅色截图上用黑字，两种都不会「看不见」。
  const uint32_t px =
      g.canvas_mode ? canvas_pixel(pt.x, pt.y) : screenshot::pixel_at(g.snap, pt.x, pt.y);
  const int pr = static_cast<int>((px >> 16) & 0xFF);
  const int pg = static_cast<int>((px >> 8) & 0xFF);
  const int pb = static_cast<int>(px & 0xFF);
  g.text_bg = RGB(pr, pg, pb);
  // 相对亮度（sRGB 近似，够用）：亮底配黑字，暗底配白字。
  const int luma = (pr * 299 + pg * 587 + pb * 114) / 1000;
  g.text_fg = luma > 140 ? RGB(0, 0, 0) : RGB(255, 255, 255);
  if (g.text_bg_brush != nullptr) ::DeleteObject(g.text_bg_brush);
  g.text_bg_brush = ::CreateSolidBrush(g.text_bg);

  g.edit = ::CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_LEFT | ES_AUTOHSCROLL, x, y,
                             scaled(220), scaled(24), g.hwnd, nullptr,
                             ::GetModuleHandleW(nullptr), nullptr);
  if (g.edit == nullptr) return;
  // 字体跟随 DPI（DEFAULT_GUI_FONT 是固定 96 DPI 字号，高缩放下会显得比框小一号）。
  HFONT font = edit_hfont(std::max(scaled(15), 12));
  ::SendMessageW(g.edit, WM_SETFONT,
                 reinterpret_cast<WPARAM>(font != nullptr ? font
                                                         : ::GetStockObject(DEFAULT_GUI_FONT)),
                 TRUE);
  g.edit_old_proc = reinterpret_cast<WNDPROC>(::SetWindowLongPtrW(
      g.edit, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(edit_proc)));
  ::SetFocus(g.edit);
  g.text_shape = -1;
  invalidate();
}

// 线宽数字输入框：点工具栏那个「N px」框，就地弹出只能输数字的小 EDIT，
// Enter/失焦提交、Esc 取消。比原来 5 个圆点更直观（用户反馈：线宽不明显）。
void begin_thickness_edit() {
  if (g.edit != nullptr) commit_text(true);
  if (g.hwnd == nullptr) return;
  const ToolbarLayout layout = layout_toolbar();
  const RectF* box = nullptr;
  for (const ToolItem& item : layout.items) {
    if (item.cmd == overlay_cmd(kOverlaySlotThicknessFirst)) {
      box = &item.rect;
      break;
    }
  }
  if (box == nullptr) return;
  // 工具栏布局用的是「屏幕坐标」（normal=虚屏、canvas/pin=窗口所在屏幕矩形），
  // 转客户区只要减去窗口原点即可；**不能**用 to_client（它把入参当画布坐标再走 view 变换）。
  const RECT sr = screen_rect();
  const sm::PointI client{static_cast<int>(box->x) - sr.left,
                          static_cast<int>(box->y) - sr.top};
  const int w = std::max(scaled(40), static_cast<int>(box->w));
  const int h = std::max(scaled(22), static_cast<int>(box->h));
  // 数字框用深底白字（与暗色工具栏一致），不采屏幕像素 —— 它是控件，不是「写在图上」。
  g.text_bg = RGB(30, 30, 32);
  g.text_fg = RGB(255, 255, 255);
  if (g.text_bg_brush != nullptr) ::DeleteObject(g.text_bg_brush);
  g.text_bg_brush = ::CreateSolidBrush(g.text_bg);

  g.edit = ::CreateWindowExW(0, L"EDIT", L"",
                             WS_CHILD | WS_VISIBLE | ES_LEFT | ES_CENTER | ES_NUMBER |
                                 ES_AUTOHSCROLL,
                             client.x, client.y, w, h, g.hwnd, nullptr,
                             ::GetModuleHandleW(nullptr), nullptr);
  if (g.edit == nullptr) return;
  HFONT font = edit_hfont(std::max(scaled(15), 12));
  ::SendMessageW(g.edit, WM_SETFONT,
                 reinterpret_cast<WPARAM>(font != nullptr ? font
                                                          : ::GetStockObject(DEFAULT_GUI_FONT)),
                 TRUE);
  g.edit_old_proc = reinterpret_cast<WNDPROC>(::SetWindowLongPtrW(
      g.edit, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(edit_proc)));
  const std::wstring cur = std::to_wstring(g.thickness);
  ::SetWindowTextW(g.edit, cur.c_str());
  ::SendMessageW(g.edit, EM_SETLIMITTEXT, 3, 0);
  ::SendMessageW(g.edit, EM_SETSEL, 0, -1);
  g.edit_numeric = true;
  g.text_shape = -1;
  ::SetFocus(g.edit);
  invalidate();
}

// ───────────────────────── 输出 ─────────────────────────

void notify_finish(const std::string& message, bool error_like) {
  g.diag.last_sel = g.sel;  // 快照：回调返回后 teardown 会清零 g.sel
  if (g.cb != nullptr) g.cb(g.cb_ctx, message, error_like);
}

void close_overlay(const std::string& message, bool error_like);
void destroy_overlay();  // 只关窗、不汇报结论（贴图用，见 finish_pin）

// ── 画布模式的输出（3.34.0）──
//
// 底图不是快照而是会话外置的长图缓冲；标注要合进这份缓冲（draw_shapes_on_bgra 原地画，
// 省掉一次最多 160MB 的复制）。马赛克 / 放大标注的取样源由 canvas_context 的 vx/vy 决定。
bool build_canvas_image(std::vector<uint8_t>& out, std::string& error) {
  const int w = g.canvas_w;
  const int h = g.canvas_h;
  const int pitch = g.canvas_pitch;
  if (g.canvas_px == nullptr || w <= 0 || h <= 0 || pitch < w * 4) {
    error = "长图为空";
    return false;
  }
  // assign 直接拷入，不走 resize 的整图清零（长图标注输出最多 160MB）。
  const std::size_t total = static_cast<std::size_t>(pitch) * static_cast<std::size_t>(h);
  out.assign(g.canvas_px, g.canvas_px + total);
  if (!screenshot::draw_shapes_on_bgra(out.data(), w, h, pitch, canvas_context(0, 0),
                                       doc().shapes())) {
    error = "标注合成失败";
    return false;
  }
  return true;
}

// ── 贴图编辑 / 裁切（3.42.0）──

// 结束贴图编辑：applied=true 时把工作图 + 标注合成后交给调用方写回贴图；否则交回取消。
void finish_pin_edit(bool applied) {
  PinEditFinish cb = g.pin_edit_cb;
  void* ctx = g.pin_edit_ctx;
  g.pin_edit_cb = nullptr;
  g.pin_edit_ctx = nullptr;
  std::vector<uint8_t> out;
  const int w = g.canvas_w;
  const int h = g.canvas_h;
  bool ok = true;
  if (applied) {
    out = g.pin_edit_pixels;  // 复制一份再合成，保留工作图直到窗口销毁
    ok = screenshot::draw_shapes_on_bgra(out.data(), w, h, g.canvas_pitch, canvas_context(0, 0),
                                         doc().shapes());
  }
  g.diag.captured = applied && ok;
  destroy_overlay();
  if (cb != nullptr) {
    if (applied && ok) {
      cb(ctx, true, std::move(out), w, h);
    } else {
      cb(ctx, false, std::vector<uint8_t>(), 0, 0);
    }
  }
}

// 裁切：把工作图裁到 crop_rect，标注随之平移 / 界外丢弃；压一份快照供撤销。
void apply_crop() {
  if (!g.pin_edit_mode) return;
  const sm::RectI c = sm::clamp_to(g.crop_rect, sm::RectI{0, 0, g.canvas_w, g.canvas_h});
  if (c.w < 8 || c.h < 8) {
    show_toast("裁切范围太小，拖大一点再应用", true);
    return;
  }
  State::CropSnapshot snap;
  snap.w = g.canvas_w;
  snap.h = g.canvas_h;
  snap.pixels = g.pin_edit_pixels;
  snap.shapes = doc().shapes();
  g.crop_history.push_back(std::move(snap));
  if (g.crop_history.size() > 8) g.crop_history.erase(g.crop_history.begin());

  std::vector<uint8_t> np(static_cast<std::size_t>(c.w) * static_cast<std::size_t>(c.h) * 4u);
  for (int y = 0; y < c.h; ++y) {
    std::memcpy(np.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(c.w) * 4u,
                g.pin_edit_pixels.data() + static_cast<std::size_t>(c.y + y) *
                                                static_cast<std::size_t>(g.canvas_w) * 4u +
                    static_cast<std::size_t>(c.x) * 4u,
                static_cast<std::size_t>(c.w) * 4u);
  }
  g.pin_edit_pixels = std::move(np);
  g.canvas_w = c.w;
  g.canvas_h = c.h;
  g.canvas_pitch = c.w * 4;
  g.canvas_px = g.pin_edit_pixels.data();

  std::vector<am::Shape> shapes = doc().shapes();
  am::crop_shapes(shapes, c);
  am::Doc nd;
  for (const am::Shape& s : shapes) nd.add(s);
  g.doc = std::move(nd);

  const double keep_zoom = g.view.zoom;
  g.view = cv::View{};
  g.view.cw = g.canvas_w;
  g.view.ch = g.canvas_h;
  g.view.vw = g.canvas_screen.right - g.canvas_screen.left;
  g.view.vh = g.canvas_screen.bottom - g.canvas_screen.top;
  g.view.zoom = keep_zoom;
  g.view.pan_x = 0;
  g.view.pan_y = 0;
  cv::clamp_pan(g.view);
  g.crop_mode = false;
  g.crop_dragging = false;
  g.crop_rect = sm::RectI{};
  invalidate();
}

// 撤销最近一次裁切（标注撤销栈为空时由「撤销」按钮 / Ctrl+Z 回退到这里）。
void undo_crop() {
  if (g.crop_history.empty()) {
    show_toast("没有可撤销的裁切", false);
    return;
  }
  State::CropSnapshot snap = std::move(g.crop_history.back());
  g.crop_history.pop_back();
  g.pin_edit_pixels = std::move(snap.pixels);
  g.canvas_w = snap.w;
  g.canvas_h = snap.h;
  g.canvas_pitch = snap.w * 4;
  g.canvas_px = g.pin_edit_pixels.data();
  am::Doc nd;
  for (const am::Shape& s : snap.shapes) nd.add(s);
  g.doc = std::move(nd);
  const double keep_zoom = g.view.zoom;
  g.view = cv::View{};
  g.view.cw = g.canvas_w;
  g.view.ch = g.canvas_h;
  g.view.vw = g.canvas_screen.right - g.canvas_screen.left;
  g.view.vh = g.canvas_screen.bottom - g.canvas_screen.top;
  g.view.zoom = keep_zoom;
  g.view.pan_x = 0;
  g.view.pan_y = 0;
  cv::clamp_pan(g.view);
  g.crop_mode = false;
  g.crop_rect = sm::RectI{};
  invalidate();
}

// 裁切选框的绘制（画布坐标 → 客户区，与标注同一套变换）。
void draw_crop_overlay(Gdiplus::Graphics& gfx) {
  if (!g.pin_edit_mode || !g.crop_mode) return;
  const Gdiplus::Matrix m(
      static_cast<Gdiplus::REAL>(g.view.zoom), 0.0f, 0.0f, static_cast<Gdiplus::REAL>(g.view.zoom),
      -static_cast<Gdiplus::REAL>(g.view.pan_x) * static_cast<Gdiplus::REAL>(g.view.zoom),
      -static_cast<Gdiplus::REAL>(g.view.pan_y) * static_cast<Gdiplus::REAL>(g.view.zoom));
  const Gdiplus::GraphicsState st = gfx.Save();
  gfx.SetTransform(&m);
  const float cw = static_cast<float>(g.canvas_w);
  const float ch = static_cast<float>(g.canvas_h);
  Gdiplus::SolidBrush dim(Gdiplus::Color(120, 0, 0, 0));
  if (g.crop_rect.w > 0 && g.crop_rect.h > 0) {
    const float cx = static_cast<float>(g.crop_rect.x);
    const float cy = static_cast<float>(g.crop_rect.y);
    const float cw2 = static_cast<float>(g.crop_rect.w);
    const float ch2 = static_cast<float>(g.crop_rect.h);
    gfx.FillRectangle(&dim, Gdiplus::RectF(0, 0, cw, cy));
    gfx.FillRectangle(&dim, Gdiplus::RectF(0, cy + ch2, cw, std::max(0.0f, ch - (cy + ch2))));
    gfx.FillRectangle(&dim, Gdiplus::RectF(0, cy, cx, ch2));
    gfx.FillRectangle(&dim,
                      Gdiplus::RectF(cx + cw2, cy, std::max(0.0f, cw - (cx + cw2)), ch2));
    Gdiplus::Pen pen(Gdiplus::Color(255, 0x00, 0x93, 0xF9), 2.0f);
    gfx.DrawRectangle(&pen, cx, cy, cw2, ch2);
  } else {
    gfx.FillRectangle(&dim, Gdiplus::RectF(0, 0, cw, ch));
  }
  gfx.Restore(st);
}

// 结束画布编辑：先把回调取下来（release_resources 会清空 g），再销毁窗口，最后通知会话。
// 顺序不能反：会话在回调里会重新显示自己的窗口，若覆盖层还活着会盖住它。
void finish_canvas(bool output_done) {
  CanvasFinish cb = g.canvas_cb;
  void* ctx = g.canvas_ctx;
  g.canvas_cb = nullptr;
  g.canvas_ctx = nullptr;
  g.diag.captured = output_done;
  destroy_overlay();
  if (cb != nullptr) cb(ctx, output_done, !output_done);
}

void finish_copy_canvas() {
  std::vector<uint8_t> buf;
  std::string error;
  if (!build_canvas_image(buf, error)) {
    show_toast(error, true);
    return;
  }
  if (!screenshot::image_io::copy_bgra(g.hwnd, buf.data(), g.canvas_w, g.canvas_h, g.canvas_pitch,
                                       error)) {
    show_toast(error.empty() ? "复制失败" : error, true);
    return;
  }
  if (g.opt.also_save) {
    const std::wstring target = screenshot::image_io::resolve_target(
        g.opt.save_dir, g.opt.name_template, g.opt.format);
    std::string save_error;
    if (!screenshot::image_io::save_bgra(target, buf.data(), g.canvas_w, g.canvas_h,
                                         g.canvas_pitch, g.opt.format, g.opt.jpeg_quality,
                                         save_error)) {
      show_toast("已复制，但保存失败：" + save_error, true);
      return;
    }
  }
  finish_canvas(true);
}

void finish_save_canvas() {
  std::wstring dir = g.opt.save_dir;
  if (dir.empty()) dir = screenshot::image_io::pictures_dir();
  const std::wstring suggested =
      screenshot::image_io::default_path(dir, g.opt.name_template, g.opt.format);
  const std::wstring path =
      screenshot::image_io::ask_save_path(g.hwnd, suggested, g.opt.format);
  if (path.empty()) return;  // 取消不是错误
  std::vector<uint8_t> buf;
  std::string error;
  if (!build_canvas_image(buf, error)) {
    show_toast(error, true);
    return;
  }
  if (!screenshot::image_io::save_bgra(path, buf.data(), g.canvas_w, g.canvas_h, g.canvas_pitch,
                                       g.opt.format, g.opt.jpeg_quality, error)) {
    show_toast(error.empty() ? "保存失败" : error, true);
    return;
  }
  finish_canvas(true);
}

// 贴图只贴**当前视口**：整张长图可能有几万像素高，贴成窗口会被系统夹成一条细线，
// 而且在长图上贴图本来也没意义（要看的地方就是屏幕上正在看的那一段）。
void finish_pin_canvas() {
  const cv::RectI src = cv::visible_src(g.view);
  if (src.w <= 0 || src.h <= 0 || g.canvas_px == nullptr) {
    show_toast("当前视口为空", true);
    return;
  }
  const int w = src.w;
  const int h = src.h;
  std::vector<uint8_t> buf(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u);
  for (int y = 0; y < h; ++y) {
    std::memcpy(buf.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4u,
                g.canvas_px +
                    static_cast<std::size_t>(src.y + y) * static_cast<std::size_t>(g.canvas_pitch) +
                    static_cast<std::size_t>(src.x) * 4u,
                static_cast<std::size_t>(w) * 4u);
  }
  if (!screenshot::draw_shapes_on_bgra(buf.data(), w, h, w * 4, canvas_context(src.x, src.y),
                                       doc().shapes())) {
    show_toast("标注合成失败", true);
    return;
  }
  pin_window::Options opt;
  opt.topmost = g.opt.pin_top;
  opt.show_border = g.opt.pin_border;
  const POINT pos{g.canvas_screen.left, g.canvas_screen.top};
  CanvasFinish cb = g.canvas_cb;
  void* ctx = g.canvas_ctx;
  g.canvas_cb = nullptr;
  g.canvas_ctx = nullptr;
  g.diag.captured = true;
  destroy_overlay();
  std::string error;
  if (!pin_window::show_pin_owned(std::move(buf), w, h, pos, opt, error)) {
    if (cb != nullptr) cb(ctx, false, false);
    return;
  }
  if (cb != nullptr) cb(ctx, true, false);
}

void finish_copy() {
  if (g.canvas_mode) {
    finish_copy_canvas();
    return;
  }
  const RECT sel = g.sel;
  if (!sel_valid(sel)) {
    show_toast("请先框选区域", true);
    return;
  }
  std::string error;
  const bool ok = screenshot::image_io::copy_region(g.hwnd, g.snap, doc().shapes(), sel, error);
  if (!ok) {
    show_toast(error.empty() ? "复制失败" : error, true);
    return;
  }
  std::wstring saved_path;
  if (g.opt.also_save) {
    const std::wstring target = screenshot::image_io::resolve_target(g.opt.save_dir,
                                                                    g.opt.name_template,
                                                                    g.opt.format);
    std::string save_error;
    if (screenshot::image_io::save_region(g.snap, doc().shapes(), sel, target, g.opt.format,
                                          g.opt.jpeg_quality, save_error)) {
      saved_path = target;
    } else {
      show_toast("已复制，但保存失败：" + save_error, true);
      return;
    }
  }
  std::string message = "已复制到剪贴板";
  if (!saved_path.empty()) message += "（同时保存）";
  g.diag.captured = true;
  close_overlay(message, false);
}

void finish_save() {
  if (g.canvas_mode) {
    finish_save_canvas();
    return;
  }
  const RECT sel = g.sel;
  if (!sel_valid(sel)) {
    show_toast("请先框选区域", true);
    return;
  }
  std::wstring dir = g.opt.save_dir;
  if (dir.empty()) dir = screenshot::image_io::pictures_dir();
  const std::wstring suggested =
      screenshot::image_io::default_path(dir, g.opt.name_template, g.opt.format);
  const std::wstring path =
      screenshot::image_io::ask_save_path(g.hwnd, suggested, g.opt.format);
  if (path.empty()) return;  // 取消不是错误
  std::string error;
  if (!screenshot::image_io::save_region(g.snap, doc().shapes(), sel, path, g.opt.format,
                                         g.opt.jpeg_quality, error)) {
    show_toast(error.empty() ? "保存失败" : error, true);
    return;
  }
  g.diag.captured = true;
  close_overlay("已保存", false);
}

void finish_pin() {
  if (g.canvas_mode) {
    finish_pin_canvas();
    return;
  }
  const RECT sel = g.sel;
  if (!sel_valid(sel)) {
    show_toast("请先框选区域", true);
    return;
  }
  int w = 0;
  int h = 0;
  std::vector<uint8_t> pixels =
      screenshot::image_io::region_to_bgra(g.snap, doc().shapes(), sel, w, h);
  if (pixels.empty()) {
    show_toast("选区为空", true);
    return;
  }
  // 顺序（3.23.12）：**先把覆盖层关掉，再建贴图窗口**。覆盖层是 TOPMOST 全屏窗口，销毁那一
  // 刻 Windows 会把原来的前台窗口重新激活并抬到非置顶带最上层；「关闭贴图恒置顶」后贴图只是
  // 普通窗口，先建就会被这个刚被激活的窗口压住 —— 表现是贴图完全看不见（选区一带正好是原
  // 前台窗口的内容）。恒置顶开着时贴图在 TOPMOST 带，永远压得住，所以这个顺序此前没暴露。
  // 像素与选项都在关窗之前取好：destroy_overlay 会释放 snapshot 与标注文档。
  pin_window::Options opt;
  opt.topmost = g.opt.pin_top;
  opt.show_border = g.opt.pin_border;
  const POINT pos{sel.left, sel.top};
  destroy_overlay();
  std::string error;
  if (!pin_window::show_pin_owned(std::move(pixels), w, h, pos, opt, error)) {
    notify_finish(error.empty() ? "贴图失败" : error, true);
    return;
  }
  g.diag.captured = true;
  notify_finish("已贴图（滚轮缩放 / Ctrl+滚轮调透明度 / 双击关闭）", false);
}

bool has_content() {
  // 只认「用户真的动过手」：初始高亮的候选不算 —— 否则每次按 Esc 都要确认一次。
  // 画布模式只有标注算内容（长图本身是会话的，不算「这张截图要丢了」）。
  if (g.canvas_mode) return !doc().empty();
  return g.editing || !doc().empty();
}

void destroy_overlay() {
  if (g.hwnd != nullptr) ::DestroyWindow(g.hwnd);  // WM_DESTROY 里做完整清理
}

void close_overlay(const std::string& message, bool error_like) {
  notify_finish(message, error_like);
  destroy_overlay();
}

void request_cancel() {
  if (g.pin_edit_mode) {  // 贴图编辑：Esc / 关闭 = 取消编辑，贴图原样恢复
    finish_pin_edit(false);
    return;
  }
  if (has_content() && g.opt.exit_ask) {
    // 画布模式的「退出」是返回拼接，不是丢弃 —— 长图仍在会话里，文案必须照实说，
    // 否则用户会以为自己要丢掉刚拼好的那一屏。
    const wchar_t* text = g.canvas_mode ? L"当前标注尚未输出，返回拼接？"
                                        : L"当前截图尚未复制或保存，确定退出？";
    const wchar_t* title = g.canvas_mode ? L"返回拼接" : L"放弃这张截图";
    const int answer =
        ::MessageBoxW(g.hwnd, text, title, MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2);
    if (answer != IDYES) return;
  }
  if (g.canvas_mode) {
    finish_canvas(false);
    return;
  }
  close_overlay("已取消截图", false);
}

// ───────────────────────── 输入 ─────────────────────────

void apply_toolbar_command(Cmd cmd) {
  const int slot = overlay_slot_of(static_cast<int>(cmd));
  if (slot == kOverlaySlotPointer) {
    g.tool = -1;
    g.crop_mode = false;
    g.crop_rect = sm::RectI{};
  } else if (slot >= kOverlaySlotToolFirst && slot < kOverlaySlotToolFirst + am::kToolCount) {
    g.tool = slot - kOverlaySlotToolFirst;
    g.crop_mode = false;
    g.crop_rect = sm::RectI{};
  } else if (slot == kOverlaySlotUndo) {
    // 贴图编辑：标注撤销栈空了就回退最近一次裁切（3.42.0）。
    if (g.pin_edit_mode && !doc().can_undo() && !g.crop_history.empty()) {
      undo_crop();
      return;
    }
    if (!doc().undo()) show_toast("没有可撤销的操作", false);
  } else if (slot == kOverlaySlotRedo) {
    if (!doc().redo()) show_toast("没有可重做的操作", false);
  } else if (slot == kOverlaySlotCrop) {
    if (g.pin_edit_mode) {
      g.crop_mode = !g.crop_mode;
      g.crop_rect = sm::RectI{};
      g.crop_dragging = false;
      g.tool = -1;
    }
    invalidate();
    return;
  } else if (slot == kOverlaySlotDone) {
    if (g.pin_edit_mode) finish_pin_edit(true);
    return;
  } else if (slot == kOverlaySlotCropApply) {
    apply_crop();
    return;
  } else if (slot == kOverlaySlotCropCancel) {
    g.crop_mode = false;
    g.crop_rect = sm::RectI{};
    g.crop_dragging = false;
    invalidate();
    return;
  } else if (slot == kOverlaySlotCopy) {
    finish_copy();
    return;
  } else if (slot == kOverlaySlotSave) {
    finish_save();
    return;
  } else if (slot == kOverlaySlotPin) {
    finish_pin();
    return;
  } else if (slot == kOverlaySlotClose) {
    request_cancel();
    return;
  } else if (slot >= kOverlaySlotColorFirst && slot < kOverlaySlotColorFirst + kOverlaySlotColorCount) {
    g.color = kOverlayColors[slot - kOverlaySlotColorFirst];
    // 改颜色时同步到当前选中的标注（否则用户会以为「改了没反应」）。
    if (doc().selected() >= 0) {
      am::Shape shape = *doc().at(doc().selected());
      shape.argb = g.color;
      doc().replace(doc().selected(), shape);
    }
  } else if (slot == kOverlaySlotThicknessFirst) {
    begin_thickness_edit();  // 点数字框就地输入具体线宽
    return;
  } else if (slot == kOverlaySlotDelete) {
    if (doc().selected() >= 0) doc().remove(doc().selected());
  }
  invalidate();
}

// 悬停自动跟随（3.35.6）：按 pick_candidate_index 更新 chain_index 并同步预高亮选区。
// 三个入口共用（同步链 / UIA 回报 / begin 的首次识别），各写一份必然漂移。
// 只在「未进入编辑阶段」生效 —— 编辑阶段选区已定，鼠标动不能再改它。
void apply_hover_selection() {
  if (g.editing) return;
  if (g.chain.empty()) {
    g.sel = RECT{0, 0, 0, 0};
    return;
  }
  std::vector<sm::RectI> rects;
  rects.reserve(g.chain.size());
  for (const screenshot::snap::Candidate& c : g.chain) {
    rects.push_back(sm::RectI{c.rc.left, c.rc.top, c.rc.right - c.rc.left, c.rc.bottom - c.rc.top});
  }
  const int next = sm::pick_candidate_index(rects, sm::PointI{g.cursor.x, g.cursor.y}, scaled(4));
  if (next >= 0 && next != g.chain_index) g.chain_index = next;
  g.sel = g.chain[static_cast<std::size_t>(g.chain_index)].rc;
}

void update_element_chain(bool force) {
  const int64_t now = now_ms();
  if (!force && now - g.last_chain_ms < 40) return;
  g.last_chain_ms = now;
  if (g.opt.detect_level >= 2) {
    // UIA 档：**只投递请求**，结果由 kMsgSnapReady 异步取回。
    // 3.23.0 这里直接 return，等于 UIA 档只在 begin() 里算过一次 —— 鼠标移动完全没有新请求，
    // 覆盖层就永远停在那一次的结果上（用户看到的就是「元素档完全没反应」）。
    g.daemon.request(g.cursor, screenshot::snap::Level::Elements, g.hwnd);
    return;
  }
  const auto level = screenshot::snap::level_at(g.opt.detect_level);
  g.chain = screenshot::snap::chain_at(g.cursor, level, 0, g.hwnd);
  if (g.chain.empty()) {
    g.chain_index = 0;
  } else if (g.chain_index >= static_cast<int>(g.chain.size())) {
    g.chain_index = 0;
  }
  // 未进入编辑阶段时，选区预显示为光标下**最深**的候选（指向即选，3.35.6）。
  apply_hover_selection();
}

// 手柄几何（定义在下面，on_mouse_move 与按下/抬起都要用）
sm::Handle hit_handle_at(const sm::PointI& pt);
sm::Handle handle_at_point(const sm::PointI& pt);
void apply_handle_drag(const sm::PointI& pt);
void update_cursor_shape();

void on_mouse_move(POINT client) {
  const sm::PointI pt = to_pt(client);
  g.cursor.x = pt.x;
  g.cursor.y = pt.y;
  g.cursor_inside = true;

  if (g.pin_edit_mode && g.crop_dragging) {
    g.crop_rect =
        sm::clamp_to(sm::normalize(g.crop_drag_start, pt), sm::RectI{0, 0, g.canvas_w, g.canvas_h});
    invalidate();
    return;
  }

  if (g.canvas_mode && g.panning) {
    // 平移是画布模式独有的：按**视口位移 / zoom** 换回画布位移，
    // 否则放大到 4 倍时拖一格会跳四格，手感完全对不上。
    const double z = g.view.zoom > 0.0 ? g.view.zoom : 1.0;
    g.view.pan_x =
        g.pan_start_x - static_cast<int>(std::lround((client.x - g.pan_origin.x) / z));
    g.view.pan_y =
        g.pan_start_y - static_cast<int>(std::lround((client.y - g.pan_origin.y) / z));
    cv::clamp_pan(g.view);
    invalidate();
    return;
  }

  if (g.dragging_sel) {
    // 脏区只盖「旧选区 ∪ 新选区」：整屏重绘在 4K 下是拖框卡顿的主因之一。
    const RECT old_sel = g.sel;
    g.sel = current_selection();
    invalidate_drag_region(old_sel, g.sel);
    return;
  }
  if (g.drag_handle != sm::Handle::None) {
    const RECT old_sel = g.sel;
    apply_handle_drag(pt);
    invalidate_drag_region(old_sel, g.sel);
    return;
  }
  if (g.moving_sel) {
    // 平移整个选区：把位移夹在虚屏内（拖出屏幕后选区就再也抓不回来了，
    // 与 resize_by_handle 的 bounds 约束同一条理由）。
    const int base_l = static_cast<int>(g.move_base.left);
    const int base_t = static_cast<int>(g.move_base.top);
    const int base_w = static_cast<int>(g.move_base.right - g.move_base.left);
    const int base_h = static_cast<int>(g.move_base.bottom - g.move_base.top);
    const RECT v = screen_rect();
    const int dx = std::clamp(pt.x - g.move_origin.x, static_cast<int>(v.left) - base_l,
                              static_cast<int>(v.right) - (base_l + base_w));
    const int dy = std::clamp(pt.y - g.move_origin.y, static_cast<int>(v.top) - base_t,
                              static_cast<int>(v.bottom) - (base_t + base_h));
    const RECT old_sel = g.sel;
    g.sel = RECT{base_l + dx, base_t + dy, base_l + dx + base_w, base_t + dy + base_h};
    invalidate_drag_region(old_sel, g.sel);
    return;
  }
  if (g.drawing) {
    if (am::is_drag_tool(static_cast<am::Tool>(g.tool))) {
      g.draft.pts.push_back(pt);
      g.draft.rect = am::shape_bounds(g.draft);
    } else if (am::is_two_point_tool(static_cast<am::Tool>(g.tool))) {
      g.draft.pts.resize(2);
      g.draft.pts[1] = pt;
      g.draft.rect = am::shape_bounds(g.draft);
    } else {
      g.draft.rect = am::clamp_to_selection(sm::normalize(g.shape_origin, pt), to_ri(active_rect()));
    }
    invalidate();
    return;
  }
  if (g.dragging_shape >= 0) {
    const int dx = pt.x - g.shape_origin.x;
    const int dy = pt.y - g.shape_origin.y;
    am::Shape moved = g.shape_base;
    am::translate_shape(moved, dx, dy);
    doc().replace(g.dragging_shape, moved);
    invalidate();
    return;
  }

  const Cmd hover = g.editing ? hit_toolbar(client) : CMD_NONE;
  if (hover != g.hover) {
    g.hover = hover;
    invalidate();
  }
  if (!g.editing) update_element_chain(false);
  invalidate();
}

sm::Handle hit_handle_at(const sm::PointI& pt) {
  // 画布模式没有「选区手柄」这回事：整张长图都是编辑区，拖边角改的是选图范围，
  // 在这里会变成「想把长图拉宽」，是纯粹的误操作。
  if (!g.editing || g.canvas_mode) return sm::Handle::None;
  const sm::RectI sel{g.sel.left, g.sel.top, g.sel.right - g.sel.left, g.sel.bottom - g.sel.top};
  return sm::hit_handle(sel, pt, scaled(kHandleSize), scaled(kMinSelection));
}

// 手柄 / 边的命中：先按容差认 8 个手柄；**点在选区之外**时，就近的那条边（或角）也算命中。
//
// 为什么必须这样：用户明确要求「点截图范围右侧，右边框应该跟到点击的位置」。只认 ±tol
// 的一圈会让「点在右侧空白处」落到后面的「重新拖一个选区」分支上，与期待正好相反。
// 外侧的判定按半平面分区（左/右/上/下各占一半，角上取两边），因此无论点多远，
// 被拖动的那条边一定是「离你最近、且方向正确」的那一条。
sm::Handle handle_at_point(const sm::PointI& pt) {
  const sm::Handle tol = hit_handle_at(pt);  // 注：不能用 near —— windows.h 里 near/far 是宏
  if (tol != sm::Handle::None) return tol;
  if (!g.editing || g.canvas_mode || !sel_valid(g.sel)) return sm::Handle::None;

  const bool out_l = pt.x < g.sel.left;
  const bool out_r = pt.x > g.sel.right;
  const bool out_t = pt.y < g.sel.top;
  const bool out_b = pt.y > g.sel.bottom;
  if (!out_l && !out_r && !out_t && !out_b) return sm::Handle::None;  // 在选区内

  if (out_l && out_t) return sm::Handle::TopLeft;
  if (out_r && out_t) return sm::Handle::TopRight;
  if (out_l && out_b) return sm::Handle::BottomLeft;
  if (out_r && out_b) return sm::Handle::BottomRight;
  if (out_l) return sm::Handle::Left;
  if (out_r) return sm::Handle::Right;
  if (out_t) return sm::Handle::Top;
  return sm::Handle::Bottom;
}

// 按当前 drag_handle 与 handle_origin 重算选区（按下与拖动共用同一条公式）。
void apply_handle_drag(const sm::PointI& pt) {
  const sm::RectI base{static_cast<int>(g.handle_base.left),
                       static_cast<int>(g.handle_base.top),
                       static_cast<int>(g.handle_base.right - g.handle_base.left),
                       static_cast<int>(g.handle_base.bottom - g.handle_base.top)};
  const RECT v = screen_rect();
  const sm::RectI bounds{v.left, v.top, v.right - v.left, v.bottom - v.top};
  const sm::RectI resized =
      sm::resize_by_handle(base, g.drag_handle, pt.x - g.handle_origin.x, pt.y - g.handle_origin.y,
                           scaled(kMinSelection), bounds);
  g.sel = RECT{resized.x, resized.y, resized.right(), resized.bottom()};
}

void start_pan(POINT client) {
  g.panning = true;
  g.pan_origin = client;
  g.pan_start_x = g.view.pan_x;
  g.pan_start_y = g.view.pan_y;
  ::SetCapture(g.hwnd);
  ::SetCursor(::LoadCursorW(nullptr, (LPCWSTR)IDC_SIZEALL));
}

void on_lbutton_down(POINT client) {
  // 数字框 / 文字框打开时，点画面任意处先提交 —— 否则要点「确定」或按 Enter 才生效
  //（覆盖层是工具窗口，点客户区不一定触发 EDIT 的 WM_KILLFOCUS，用户实测要按 Enter）。
  if (g.edit != nullptr) commit_text(true);
  const sm::PointI pt = to_pt(client);
  g.cursor.x = pt.x;
  g.cursor.y = pt.y;
  if (g.editing && !g.canvas_mode && pt.x >= g.sel.left && pt.x < g.sel.right &&
      pt.y >= g.sel.top && pt.y < g.sel.bottom) {
    g.edit_touched = true;
  }

  // 贴图编辑的裁切模式：左键在画布内拖出裁切矩形（不进标注流程）。
  if (g.pin_edit_mode && g.crop_mode) {
    if (pt.x >= 0 && pt.y >= 0 && pt.x < g.canvas_w && pt.y < g.canvas_h) {
      g.crop_dragging = true;
      g.crop_drag_start = pt;
      g.crop_rect = sm::RectI{pt.x, pt.y, 0, 0};
      ::SetCapture(g.hwnd);
      invalidate();
    }
    return;
  }

  // 画布模式：空格+左键在任何工具下都是平移（与看图软件一致），优先于标注。
  if (g.canvas_mode && (::GetKeyState(VK_SPACE) & 0x8000) != 0) {
    start_pan(client);
    return;
  }

  if (g.editing) {
    const Cmd cmd = hit_toolbar(client);
    if (cmd != CMD_NONE) {
      apply_toolbar_command(cmd);
      return;
    }
    const sm::Handle handle = handle_at_point(pt);
    if (handle != sm::Handle::None) {
      // 点在选区**外面**时，先把对应的边搬到点击处，再以这个矩形为基准拖动 ——
      // 于是「单击右侧空白」当场就把右边框拉过去（不必先拖一段距离），
      // 之后的拖动从这个位置继续。这是用户明确要求的手感。
      const bool inside = pt.x >= g.sel.left && pt.x <= g.sel.right && pt.y >= g.sel.top &&
                          pt.y <= g.sel.bottom;
      RECT base = g.sel;
      if (!inside) {
        const bool l = handle == sm::Handle::Left || handle == sm::Handle::TopLeft ||
                       handle == sm::Handle::BottomLeft;
        const bool r = handle == sm::Handle::Right || handle == sm::Handle::TopRight ||
                       handle == sm::Handle::BottomRight;
        const bool t = handle == sm::Handle::Top || handle == sm::Handle::TopLeft ||
                       handle == sm::Handle::TopRight;
        const bool b = handle == sm::Handle::Bottom || handle == sm::Handle::BottomLeft ||
                       handle == sm::Handle::BottomRight;
        if (l) base.left = pt.x;
        if (r) base.right = pt.x;
        if (t) base.top = pt.y;
        if (b) base.bottom = pt.y;
      }
      g.drag_handle = handle;
      g.handle_base = base;
      g.handle_origin = pt;
      apply_handle_drag(pt);  // 立刻生效一次：单击不拖也看得见边框跟过来
      ::SetCapture(g.hwnd);
      return;
    }
    if (g.tool < 0) {
      // 指针模式：优先选中/移动已有标注；没有标注则**平移整个选区**（工具栏第一个按钮的语义）。
      const int hit = am::hit_shape(doc().shapes(), pt, scaled(kGrabTolerance));
      doc().select(hit);
      if (hit >= 0) {
        g.dragging_shape = hit;
        g.shape_origin = pt;
        g.shape_base = *doc().at(hit);
        ::SetCapture(g.hwnd);
      } else if (g.canvas_mode) {
        // 长图上没有「选区」可拖，指针工具在空白处按下 = 平移画面。
        start_pan(client);
      } else {
        g.moving_sel = true;
        g.move_base = g.sel;
        g.move_origin = pt;
        ::SetCapture(g.hwnd);
      }
      invalidate();
      return;
    }
    if (am::is_text_tool(static_cast<am::Tool>(g.tool))) {
      begin_text(pt);
      return;
    }
    if (am::Tool::Number == static_cast<am::Tool>(g.tool)) {
      const int size = scaled(8 + g.thickness * 4);
      am::Shape shape;
      shape.tool = am::Tool::Number;
      shape.rect = sm::RectI{pt.x - size / 2, pt.y - size / 2, size, size};
      shape.argb = g.color;
      shape.thickness = g.thickness;
      shape.number = am::next_number(doc().shapes());
      doc().add(shape);
      invalidate();
      return;
    }
    g.drawing = true;
    g.shape_origin = pt;
    g.draft = am::Shape{};
    g.draft.tool = static_cast<am::Tool>(g.tool);
    g.draft.argb = g.color;
    g.draft.thickness = g.thickness;
    g.draft.pts.push_back(pt);
    if (am::is_two_point_tool(g.draft.tool)) g.draft.pts.push_back(pt);
    g.draft.rect = sm::RectI{pt.x, pt.y, 1, 1};
    ::SetCapture(g.hwnd);
    return;
  }

  // 选区阶段：从按下点开始拖框；若只是单击，则采用当前高亮的候选。
  g.dragging_sel = true;
  g.drag_start = pt;
  ::SetCapture(g.hwnd);
  invalidate();
}

void on_lbutton_up(POINT client) {
  const sm::PointI pt = to_pt(client);

  if (g.crop_dragging) {
    g.crop_dragging = false;
    ::ReleaseCapture();
    if (g.crop_rect.w < 8 || g.crop_rect.h < 8) g.crop_rect = sm::RectI{};
    invalidate();
    return;
  }
  if (g.panning) {
    g.panning = false;
    ::ReleaseCapture();
    return;
  }
  if (g.drag_handle != sm::Handle::None) {
    g.drag_handle = sm::Handle::None;
    ::ReleaseCapture();
    return;
  }
  if (g.moving_sel) {
    g.moving_sel = false;
    ::ReleaseCapture();
    return;
  }
  if (g.dragging_shape >= 0) {
    g.dragging_shape = -1;
    ::ReleaseCapture();
    return;
  }
  if (g.drawing) {
    g.drawing = false;
    ::ReleaseCapture();
    am::Shape shape = g.draft;
    const bool too_small = !am::is_track_tool(shape.tool) &&
                           (shape.rect.w < 2 || shape.rect.h < 2);
    if (!too_small && !shape.rect.empty()) {
      shape.rect = am::clamp_to_selection(shape.rect, to_ri(active_rect()));
      if (!shape.rect.empty()) doc().add(shape);
    }
    g.draft = am::Shape{};
    invalidate();
    return;
  }
  if (!g.dragging_sel) return;
  g.dragging_sel = false;
  ::ReleaseCapture();

  const sm::RectI dragged = sm::normalize(g.drag_start, pt);
  if (dragged.w < 3 && dragged.h < 3) {
    // 单击：用当前高亮的候选（元素识别结果），没有候选就沿用已有选区。
    if (!g.chain.empty()) {
      g.sel = g.chain[static_cast<std::size_t>(g.chain_index)].rc;
    }
  } else {
    g.sel = RECT{dragged.x, dragged.y, dragged.right(), dragged.bottom()};
  }
  if (sel_valid(g.sel)) {
    g.editing = true;
    g.edit_touched = false;
  }
  invalidate();
}

// 长截图触发（3.33.2）：进入编辑阶段（选区已定）后，光标落在**选区之内**滚动滚轮 =
// 立刻转成长截图会话，不再走「截图完成后 3 秒内滚动」那套全局钩子。
//
// 为什么放在滚轮上：这是用户滚页面前唯一「不改变选区」的手势 —— 左键在选区内是平移、
// 在选区外是重新框选，方向键是微调，滚轮在编辑阶段完全空闲（见 on_mousewheel 的另一分支）。
// 为什么要求光标在选区内：滚轮在选区外滚动更像「我还在调整选区大小」，不该一把转走。
//
// 判定用 lParam 的**屏幕坐标**（WM_MOUSEWHEEL 的 lParam 不是客户区坐标），与 g.sel
// 同属虚屏坐标系，可以直接比。
bool try_long_capture(int delta, POINT screen_pt) {
  if (!g.editing || g.canvas_mode || !g.opt.long_on_scroll) return false;
  // 进入编辑后，只要用户已经对截图区域做过操作，就保持普通截图编辑语义。
  // 否则绘制/移动/标注过程中滚轮会再次启动长截图会话，导致两个会话争用输入和窗口。
  if (g.edit_touched || g.tool >= 0 || g.drawing || g.dragging_shape >= 0 || g.moving_sel || g.panning ||
      !g.doc.empty()) {
    return false;
  }
  if (delta == 0) return false;
  const RECT sel = g.sel;
  if (!sel_valid(sel)) return false;
  if (screen_pt.x < sel.left || screen_pt.x >= sel.right || screen_pt.y < sel.top ||
      screen_pt.y >= sel.bottom) {
    return false;
  }
  // 与 screenshot_scroll::begin 的最小尺寸一致：太小的选区拼不出东西，退回普通截图。
  if (sel.right - sel.left < 32 || sel.bottom - sel.top < 32) return false;
  g.diag.long_request = true;
  // 空文案：普通截图的「已复制 / 已保存」收尾在这里不成立，提示交给长截图会话自己弹。
  close_overlay(std::string(), false);
  return true;
}

void on_mousewheel(int delta, POINT screen_pt) {
  // 光标停在工具栏「线宽数字框」上时，滚轮直接调线宽（[ ] 常被其它软件占用，给个可靠入口）。
  {
    POINT cpt = screen_pt;
    ::ScreenToClient(g.hwnd, &cpt);
    if ((g.editing || g.canvas_mode) &&
        hit_toolbar(cpt) == overlay_cmd(kOverlaySlotThicknessFirst)) {
      if (delta != 0) {
        const int step = delta > 0 ? 1 : -1;
        g.thickness = std::clamp(g.thickness + step, kThicknessMin, kThicknessMax);
        if (doc().selected() >= 0) {
          am::Shape shape = *doc().at(doc().selected());
          shape.thickness = g.thickness;
          doc().replace(doc().selected(), shape);
        }
        invalidate();
      }
      return;
    }
  }
  if (g.canvas_mode) {
    // Ctrl+滚轮 = 以光标为锚缩放；裸滚轮 = 纵向滚动（按画布像素算步长）。
    POINT client = screen_pt;
    ::ScreenToClient(g.hwnd, &client);
    if ((::GetKeyState(VK_CONTROL) & 0x8000) != 0) {
      const double factor = delta > 0 ? 1.15 : (1.0 / 1.15);
      cv::zoom_at(g.view, cv::PointI{client.x, client.y}, factor);
    } else {
      cv::pan_by(g.view, 0, cv::scroll_step(g.view, delta));
    }
    invalidate();
    return;
  }
  if (try_long_capture(delta, screen_pt)) return;
  if (g.editing) return;
  if (g.chain.empty()) return;
  // 滚轮切换只在光标仍位于当前候选内时生效（3.35.6）：鼠标指向别处时自动跟随已经接管，
  // 此时滚轮再切会与「指向即选」打架 —— 用户滚一下、选区却跳到另一个窗口上。
  if (g.chain_index >= 0 && g.chain_index < static_cast<int>(g.chain.size())) {
    const sm::RectI cur{g.sel.left, g.sel.top, g.sel.right - g.sel.left, g.sel.bottom - g.sel.top};
    if (!sm::cursor_in_candidate(cur, sm::PointI{g.cursor.x, g.cursor.y}, scaled(4))) return;
  }
  select_candidate(g.chain_index + (delta > 0 ? 1 : -1));
}

// 配置里「修饰键 + 主键」→ 工具条命令。查不到返回 CMD_NONE。
Cmd cmd_for_chord(uint8_t mods, int vk) {
  for (const tcfg::Item& it : g.opt.toolbar.items) {
    if (!it.visible || !tcfg::is_applicable(it.id, current_scope())) continue;
    if (it.shortcut.set() && it.shortcut.mods == mods && it.shortcut.vk == vk) {
      const int slot = slot_of_item(it.id);
      if (slot >= 0) return overlay_cmd(slot);
    }
  }
  return CMD_NONE;
}

void on_key_down(int vk, uint8_t mods) {
  if (g.edit != nullptr) return;  // 文字输入期间所有键交给 EDIT
  const bool shift = (mods & hotkey_math::kModShift) != 0;

  // 贴图编辑的裁切模式：Enter 应用 / Esc 取消（不落到下面的正常快捷键）。
  if (g.pin_edit_mode && g.crop_mode) {
    if (vk == VK_RETURN) {
      apply_crop();
      return;
    }
    if (vk == VK_ESCAPE) {
      g.crop_mode = false;
      g.crop_rect = sm::RectI{};
      g.crop_dragging = false;
      invalidate();
      return;
    }
  }

  switch (vk) {
    case VK_ESCAPE:
      request_cancel();
      return;
    case VK_RETURN:
      if (g.pin_edit_mode) {
        finish_pin_edit(true);  // 贴图编辑：Enter = 完成并写回
      } else if (g.editing) {
        finish_copy();
      } else if (sel_valid(g.sel)) {
        g.editing = true;
        invalidate();
      }
      return;
    case VK_DELETE:
    case VK_BACK:
      if (doc().selected() >= 0) {
        doc().remove(doc().selected());
        invalidate();
      }
      return;
    case VK_LEFT:
    case VK_RIGHT:
    case VK_UP:
    case VK_DOWN: {
      if (g.canvas_mode) {
        // 画布模式下方向键滚动画面（一次 1/8 视口），对齐「滚轮滚动」的手感。
        const double z = g.view.zoom > 0.0 ? g.view.zoom : 1.0;
        const int step = std::max(1, static_cast<int>(std::lround(g.view.vh / z / 8.0)));
        int dx = 0;
        int dy = 0;
        if (vk == VK_LEFT) dx = -step;
        if (vk == VK_RIGHT) dx = step;
        if (vk == VK_UP) dy = -step;
        if (vk == VK_DOWN) dy = step;
        cv::pan_by(g.view, dx, dy);
        invalidate();
        return;
      }
      if (!sel_valid(g.sel) || g.dragging_sel) return;
      g.edit_touched = true;
      const int step = sm::nudge_step(shift);
      int dx = 0;
      int dy = 0;
      if (vk == VK_LEFT) dx = -step;
      if (vk == VK_RIGHT) dx = step;
      if (vk == VK_UP) dy = -step;
      if (vk == VK_DOWN) dy = step;
      const RECT v = screen_rect();
      const sm::RectI moved = sm::nudge(
          sm::RectI{g.sel.left, g.sel.top, g.sel.right - g.sel.left, g.sel.bottom - g.sel.top}, dx,
          dy, sm::RectI{v.left, v.top, v.right - v.left, v.bottom - v.top});
      g.sel = RECT{moved.x, moved.y, moved.right(), moved.bottom()};
      invalidate();
      return;
    }
    default:
      break;
  }

  // 线宽：每次 ±1。[ ] 常被其它软件全局占用（用户实测 [ 会让画面左移），
  // 因此同时接受 - / + 与数字小键盘的 -/+；Ctrl+[ ] 也保留。
  const bool thick_minus = (vk == VK_OEM_4 || vk == VK_OEM_MINUS || vk == VK_SUBTRACT);
  const bool thick_plus = (vk == VK_OEM_6 || vk == VK_OEM_PLUS || vk == VK_ADD);
  if ((mods == 0 || mods == hotkey_math::kModCtrl) && (thick_minus || thick_plus)) {
    const int delta = thick_plus ? 1 : -1;
    g.thickness = std::clamp(g.thickness + delta, kThicknessMin, kThicknessMax);
    if (doc().selected() >= 0) {
      am::Shape shape = *doc().at(doc().selected());
      shape.thickness = g.thickness;
      doc().replace(doc().selected(), shape);
    }
    invalidate();
    return;
  }
  // 1~9：直接选第 N 个预设颜色。**不依赖 Shift** —— Shift+数字在很多机器上被输入法 /
  // 其它软件全局占用（用户实测 Shift+1/4/6/9 无反应），裸数字更可靠。
  // 若用户把某工具自定义成裸数字键，则让位给该工具（cmd_for_chord 能查到就不抢）。
  if (mods == 0 && vk >= '1' && vk <= '9' && cmd_for_chord(mods, vk) == CMD_NONE) {
    const int index = vk - '1';
    if (index < kOverlaySlotColorCount) {
      apply_toolbar_command(overlay_cmd(kOverlaySlotColorFirst + index));
      show_toast(std::string("颜色：") + shot_toolbar::kColorNames[index], false);
    }
    return;
  }
  // Shift+1~9：选第 N 个预设颜色（位置语义）。
  if (shift && vk >= '1' && vk <= '9') {
    const int index = vk - '1';
    if (index < kOverlaySlotColorCount) {
      apply_toolbar_command(overlay_cmd(kOverlaySlotColorFirst + index));
      // 明确回执：首个颜色就是默认色，选它画面不变，否则会被当成「没生效」。
      show_toast(std::string("颜色：") + shot_toolbar::kColorNames[index], false);
    }
    return;
  }
  // 其余按键统一按可配置 chord 查表（工具 + 动作；默认前 9 个工具 Ctrl+1..9、动作 Ctrl+字母）。
  // 全部转投 apply_toolbar_command：命令的副作用只写一份，键盘与鼠标不会两种行为。
  const Cmd cmd = cmd_for_chord(mods, vk);
  if (cmd != CMD_NONE) apply_toolbar_command(cmd);
}

void update_cursor_shape() {
  if (g.hwnd == nullptr) return;
  const sm::PointI pt{g.cursor.x, g.cursor.y};
  LPCWSTR name = (LPCWSTR)IDC_CROSS;
  if (g.editing) {
    // 拖动进行中优先：光标要一直停在「正在做的那个手势」的形状上，
    // 否则拖过工具栏/选区边缘时形状会来回跳。
    if (g.moving_sel || g.dragging_shape >= 0 || g.panning) {
      name = (LPCWSTR)IDC_SIZEALL;  // 四向箭头：正在平移选区 / 拖动标注 / 平移长图
    } else if (g.drawing) {
      name = (LPCWSTR)IDC_CROSS;
    } else if (g.hover != CMD_NONE) {
      name = (LPCWSTR)IDC_HAND;
    } else {
      // 命中判定用 handle_at_point 而不是 hit_handle_at：选区**外侧**也算命中（点那里会把
      // 就近那条边拉过来），光标必须同步预告这件事，否则「看着是普通箭头、点下去却改了尺寸」。
      switch (handle_at_point(pt)) {
        case sm::Handle::TopLeft:
        case sm::Handle::BottomRight:
          name = (LPCWSTR)IDC_SIZENWSE;
          break;
        case sm::Handle::TopRight:
        case sm::Handle::BottomLeft:
          name = (LPCWSTR)IDC_SIZENESW;
          break;
        case sm::Handle::Left:
        case sm::Handle::Right:
          name = (LPCWSTR)IDC_SIZEWE;
          break;
        case sm::Handle::Top:
        case sm::Handle::Bottom:
          name = (LPCWSTR)IDC_SIZENS;
          break;
        case sm::Handle::None:
          // 指针工具在选区内 = 「按下去可以整体平移」，用四向箭头预告（用户要的「十字箭头」）。
          name = g.tool < 0 ? (LPCWSTR)IDC_SIZEALL : (LPCWSTR)IDC_CROSS;
          break;
      }
    }
  }
  ::SetCursor(::LoadCursorW(nullptr, name));
}

void release_resources();

LRESULT CALLBACK overlay_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
  switch (msg) {
    case WM_ERASEBKGND:
      return 1;
    case WM_CTLCOLOREDIT: {
      // 文字输入框的配色（3.23.0）。**必须由父窗口应答**：原生 EDIT 自己只能取系统色，
      // 在暗幕上就是一个纯白框，而且深色主题下白字白底 = 什么都看不见（用户实测）。
      // 背景取点击处那一像素、前景取它的对比色（见 begin_text），所以「看起来像直接写在图上」。
      HDC dc = reinterpret_cast<HDC>(wParam);
      ::SetTextColor(dc, g.text_fg);
      ::SetBkColor(dc, g.text_bg);
      if (g.text_bg_brush == nullptr) g.text_bg_brush = ::CreateSolidBrush(g.text_bg);
      return reinterpret_cast<LRESULT>(g.text_bg_brush);
    }
    case WM_PAINT:
      paint(hwnd);
      return 0;
    case WM_MOUSEMOVE: {
      // 高回报率鼠标（1000Hz+）会在队列里积压多条 WM_MOUSEMOVE：逐条处理时拖框用的是
      // **旧坐标**，选区永远慢鼠标半步（Tools3000 CaptureInputMouse 同款处理）。抽干队列、
      // 只采用最后一条 —— 拖框 / 手柄 / 平移都是绝对坐标，中间坐标毫无价值。
      // 画笔涂鸦期间每个中间点都进笔画，绝不能合并。
      if (!g.drawing) {
        MSG coalesced{};
        int drained = 0;
        while (drained < 32 &&
               ::PeekMessageW(&coalesced, hwnd, WM_MOUSEMOVE, WM_MOUSEMOVE, PM_REMOVE)) {
          wParam = coalesced.wParam;
          lParam = coalesced.lParam;
          ++drained;
        }
      }
      POINT client{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
      // 捕获期间 lParam 可能是消息队列中较早的坐标。读取当前光标位置可以跳过
      // 队列积压，避免拖框永远落后于高回报率鼠标，且只在本窗口捕获鼠标时采用。
      if ((g.dragging_sel || g.drag_handle != sm::Handle::None || g.moving_sel || g.drawing ||
           g.dragging_shape >= 0 || g.panning) && ::GetCapture() == hwnd) {
        POINT current{};
        if (::GetCursorPos(&current)) {
          ::ScreenToClient(hwnd, &current);
          client = current;
        }
      }
      // 节流：4K 全屏每 2ms 重绘一次会拖垮手感，而 30fps 足够跟手。
      if (now_ms() - g.last_paint_ms < 16 && !g.dragging_sel && g.drag_handle == sm::Handle::None &&
          !g.drawing && g.dragging_shape < 0 && !g.panning) {
        return 0;
      }
      on_mouse_move(client);
      // 状态变了就同步一次光标：拖选区 / 拖标注 / 拖手柄期间形状要一直跟着手势走，
      // 不能等下一次 WM_SETCURSOR（它只在光标跨过窗口边界或系统决定重设时才来）。
      update_cursor_shape();
      return 0;
    }
    case WM_LBUTTONDOWN: {
      ::SetCapture(hwnd);
      on_lbutton_down(POINT{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)});
      update_cursor_shape();
      return 0;
    }
    case WM_LBUTTONUP:
      on_lbutton_up(POINT{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)});
      update_cursor_shape();
      return 0;
    case WM_MBUTTONDOWN:
      // 中键拖动平移（长图编辑的第二种平移手势，看图软件同款）。
      if (g.canvas_mode) {
        start_pan(POINT{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)});
        return 0;
      }
      break;
    case WM_MBUTTONUP:
      if (g.panning) {
        g.panning = false;
        ::ReleaseCapture();
        return 0;
      }
      break;
    case WM_RBUTTONUP:
      request_cancel();
      return 0;
    case WM_MOUSEWHEEL:
      // lParam 是**屏幕坐标**（不是客户区），长截图触发判定要用它（3.33.2）。
      on_mousewheel(static_cast<short>(HIWORD(wParam)), POINT{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)});
      return 0;
    case WM_SETCURSOR:
      if (LOWORD(lParam) == HTCLIENT) {
        update_cursor_shape();
        return TRUE;
      }
      break;
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN: {
      // 采样全部修饰键（3.42.0 起 chord 可带 Ctrl/Alt/Shift/Win 任意组合）。
      uint8_t mods = 0;
      if ((::GetKeyState(VK_CONTROL) & 0x8000) != 0) mods |= hotkey_math::kModCtrl;
      if ((::GetKeyState(VK_MENU) & 0x8000) != 0) mods |= hotkey_math::kModAlt;
      if ((::GetKeyState(VK_SHIFT) & 0x8000) != 0) mods |= hotkey_math::kModShift;
      if ((::GetKeyState(VK_LWIN) & 0x8000) != 0 || (::GetKeyState(VK_RWIN) & 0x8000) != 0) {
        mods |= hotkey_math::kModWin;
      }
      on_key_down(static_cast<int>(wParam), mods);
      return 0;
    }
    case WM_CHAR:
      // 文字输入走子控件 EDIT，主窗口吞掉字符避免响铃。
      return 0;
    case kMsgSnapReady: {
      std::vector<screenshot::snap::Candidate> chain;
      if (g.daemon.take(chain)) {
        g.chain = std::move(chain);
        if (g.chain_index >= static_cast<int>(g.chain.size())) g.chain_index = 0;
        // UIA 结果同样走「指向即选」（与同步链同一份 pick_candidate_index，3.35.6）。
        apply_hover_selection();
        invalidate();
      }
      return 0;
    }
    case WM_TIMER:
      if (wParam == kIdleTimer) {
        if (now_ms() > g.toast_until && !g.toast.empty()) {
          g.toast.clear();
          ::KillTimer(hwnd, kIdleTimer);
          invalidate();
        }
      }
      return 0;
    case WM_DPICHANGED:
      invalidate();
      return 0;
    case WM_DESTROY:
      // 完整清理放在这里（窗口销毁是唯一入口：复制/保存/贴图/取消/退出都走 DestroyWindow）。
      release_resources();
      return 0;
    default:
      break;
  }
  return ::DefWindowProcW(hwnd, msg, wParam, lParam);
}

bool ensure_class() {
  static bool registered = false;
  if (registered) return true;
  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  wc.style = CS_HREDRAW | CS_VREDRAW;
  wc.lpfnWndProc = overlay_proc;
  wc.hInstance = ::GetModuleHandleW(nullptr);
  wc.hCursor = ::LoadCursorW(nullptr, (LPCWSTR)IDC_CROSS);
  wc.lpszClassName = kClass;
  if (!::RegisterClassExW(&wc) && ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;
  registered = true;
  return true;
}

void release_resources() {
  if (g.edit != nullptr) {
    HWND edit = g.edit;
    g.edit = nullptr;
    ::DestroyWindow(edit);
  }
  g.edit_numeric = false;
  release_backbuffer();
  g.daemon.stop();
  screenshot::free_snapshot(g.snap);
  g.active = false;
  g.editing = false;
  g.drawing = false;
  g.draft = am::Shape{};
  g.shape_base = am::Shape{};
  g.moving_sel = false;
  g.dragging_sel = false;
  g.drag_handle = sm::Handle::None;
  g.dragging_shape = -1;
  g.tool = -1;
  std::vector<screenshot::snap::Candidate>().swap(g.chain);
  g.chain_index = 0;
  g.doc = am::Doc{};
  g.sel = RECT{0, 0, 0, 0};
  // 画布模式的状态一律在这里清掉：外置指针不归我们释放，只是不再引用。
  g.canvas_mode = false;
  g.canvas_px = nullptr;
  g.canvas_w = 0;
  g.canvas_h = 0;
  g.canvas_pitch = 0;
  g.canvas_screen = RECT{0, 0, 0, 0};
  g.view = cv::View{};
  g.doc_ext = nullptr;
  g.canvas_cb = nullptr;
  g.canvas_ctx = nullptr;
  // 贴图编辑 / 裁切状态（3.42.0）一并清掉。
  g.pin_edit_mode = false;
  std::vector<uint8_t>().swap(g.pin_edit_pixels);
  g.pin_edit_cb = nullptr;
  g.pin_edit_ctx = nullptr;
  g.crop_mode = false;
  g.crop_dragging = false;
  g.crop_handle = sm::Handle::None;
  g.crop_rect = sm::RectI{};
  std::vector<State::CropSnapshot>().swap(g.crop_history);
  g.panning = false;
  g.toast.clear();
  g.hwnd = nullptr;
  if (g.text_bg_brush != nullptr) {
    ::DeleteObject(g.text_bg_brush);
    g.text_bg_brush = nullptr;
  }
  edit_hfont(0);  // 释放缓存的输入框字体（GDI 对象不能活过窗口销毁）
}

// 抢前台（普通截图与长图标注共用）。
//
// 前台是**提权窗口**（任务管理器 / 管理员命令行）时，低完整性进程调 SetForegroundWindow
// 会被拒绝：窗口虽然置顶显示了，却拿不到键盘焦点 —— 用户看到窗口却按 Esc / Ctrl+C
// 都没反应，体感仍然是「快捷键没生效」。这里依次尝试：直接抢 → 提到最前再抢 →
// 把输入队列挂到前台线程上抢（绕过前台锁的标准做法，UIPI 下 attach 会失败，无副作用）。
bool activate_self() {
  bool activated = ::SetForegroundWindow(g.hwnd) != FALSE;
  if (!activated) {
    ::BringWindowToTop(g.hwnd);
    ::SetWindowPos(g.hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    activated = ::SetForegroundWindow(g.hwnd) != FALSE;
  }
  if (!activated) {
    const HWND fg = ::GetForegroundWindow();
    const DWORD fg_tid = fg != nullptr ? ::GetWindowThreadProcessId(fg, nullptr) : 0;
    const DWORD self_tid = ::GetCurrentThreadId();
    bool attached = false;
    if (fg_tid != 0 && fg_tid != self_tid) {
      attached = ::AttachThreadInput(self_tid, fg_tid, TRUE) != FALSE;
    }
    if (attached) {
      ::BringWindowToTop(g.hwnd);
      activated = ::SetForegroundWindow(g.hwnd) != FALSE;
      ::AttachThreadInput(self_tid, fg_tid, FALSE);
    }
  }
  ::SetActiveWindow(g.hwnd);
  ::SetFocus(g.hwnd);
  return ::GetForegroundWindow() == g.hwnd;
}

}  // namespace

// ───────────────────────── 对外接口 ─────────────────────────

bool begin(const Options& opt, std::string& error) {
  error.clear();
  if (g.active) {
    error = "截图已在进行中";
    return false;
  }
  g.cb = g.cb;  // 保留已注册的回调（set_finish_callback 在进程生命周期内只设一次）
  g.opt = opt;
  g.color = opt.color;
  g.thickness = opt.thickness;
  // 上一次若是画布模式（长图标注），这些字段会残留：先清干净再走普通截图。
  g.canvas_mode = false;
  g.canvas_px = nullptr;
  g.doc_ext = nullptr;
  g.canvas_cb = nullptr;
  g.canvas_ctx = nullptr;
  g.pin_edit_mode = false;
  g.pin_edit_cb = nullptr;
  g.pin_edit_ctx = nullptr;
  g.crop_mode = false;
  g.crop_dragging = false;
  g.crop_rect = sm::RectI{};
  std::vector<State::CropSnapshot>().swap(g.crop_history);
  g.panning = false;

  std::string backend = opt.backend;
  if (backend == "auto") backend = "dxgi";
  if (backend != "dxgi") backend = "gdi";

  std::string capture_error;
  if (!screenshot::take(backend, g.snap, capture_error)) {
    error = capture_error.empty() ? "抓屏失败" : capture_error;
    return false;
  }
  g.diag.backend_used = g.snap.from_dxgi ? "dxgi" : "gdi";
  g.diag.note = g.snap.backend_error;
  g.diag.grab_ms = g.snap.grab_ms;
  g.diag.monitor_count = static_cast<int>(g.snap.tiles.size());
  g.diag.gaps = g.snap.gaps;

  if (!ensure_class()) {
    screenshot::free_snapshot(g.snap);
    error = "注册覆盖层窗口类失败";
    return false;
  }

  const RECT v = g.snap.rect();
  g.hwnd = ::CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST, kClass, L"截图", WS_POPUP, v.left,
                             v.top, v.right - v.left, v.bottom - v.top, nullptr, nullptr,
                             ::GetModuleHandleW(nullptr), nullptr);
  if (g.hwnd == nullptr) {
    screenshot::free_snapshot(g.snap);
    error = "创建覆盖层窗口失败";
    return false;
  }

  g.active = true;
  g.editing = false;
  g.edit_touched = false;
  g.diag.captured = false;      // 每次截图重置：取消/失败不能沿用上一次的完成状态
  g.diag.long_request = false;  // 长截图请求同理：上一次的请求不能漏到这一次
  g.diag.last_sel = RECT{0, 0, 0, 0};
  g.sel = RECT{0, 0, 0, 0};
  g.doc = am::Doc{};
  g.tool = -1;
  g.hover = CMD_NONE;
  g.cursor_inside = false;

  ::GetCursorPos(&g.cursor);
  const screenshot::snap::Level level = screenshot::snap::level_at(opt.detect_level);
  if (level == screenshot::snap::Level::Elements) {
    g.daemon.start(g.hwnd, kMsgSnapReady);
    g.daemon.request(g.cursor, level, g.hwnd);
  } else {
    g.chain = screenshot::snap::chain_at(g.cursor, level, 0, g.hwnd);
    // 首次识别也走「指向即选」：高亮光标下最深的候选，而不是最大的整窗（3.35.6）。
    apply_hover_selection();
  }

  ::ShowWindow(g.hwnd, SW_SHOW);
  g.diag.activated = activate_self();
  if (!g.diag.activated) {
    show_toast("前台程序是管理员权限，点一下截图窗口即可用键盘操作", false);
  }
  ::InvalidateRect(g.hwnd, nullptr, FALSE);
  return true;
}

bool begin_canvas_edit(const void* bgra, int w, int h, int pitch, int focus_row,
                       gui::annot_math::Doc* doc, const Options& opt, CanvasFinish cb, void* ctx,
                       std::string& error) {
  error.clear();
  if (g.active) {
    error = "截图已在进行中";
    return false;
  }
  if (bgra == nullptr || w < 32 || h < 32 || pitch < w * 4) {
    error = "长图为空";
    return false;
  }
  g.cb = g.cb;  // 同 begin：进程级回调只设一次
  g.opt = opt;
  g.color = opt.color;
  g.thickness = opt.thickness;

  if (!ensure_class()) {
    error = "注册覆盖层窗口类失败";
    return false;
  }

  // 与普通截图同一种窗口形态：铺满整个虚屏（工具条位置、缩放、坐标换算都按客户区算）。
  // 没有快照可读，直接问系统要虚屏矩形。
  const int vx = ::GetSystemMetrics(SM_XVIRTUALSCREEN);
  const int vy = ::GetSystemMetrics(SM_YVIRTUALSCREEN);
  const int vw = ::GetSystemMetrics(SM_CXVIRTUALSCREEN);
  const int vh = ::GetSystemMetrics(SM_CYVIRTUALSCREEN);
  if (vw <= 0 || vh <= 0) {
    error = "取不到虚拟屏幕尺寸";
    return false;
  }

  g.hwnd = ::CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST, kClass, L"长图标注", WS_POPUP, vx, vy,
                             vw, vh, nullptr, nullptr, ::GetModuleHandleW(nullptr), nullptr);
  if (g.hwnd == nullptr) {
    error = "创建长图标注窗口失败";
    return false;
  }

  g.active = true;
  // editing = true：借用普通截图「已进入标注阶段」的全套分支（工具条、工具切换、
  // 标注拖拽、文字输入）。差异只在于没有选区，凡是用到 g.sel 的地方都被
  // active_rect() / canvas_mode 分支挡住（见 hit_handle_at、layout_toolbar）。
  g.editing = true;
  g.canvas_mode = true;
  g.pin_edit_mode = false;  // 长图标注不是贴图编辑（工具栏作用域不同）
  g.canvas_px = static_cast<const uint8_t*>(bgra);
  g.canvas_w = w;
  g.canvas_h = h;
  g.canvas_pitch = pitch;
  g.canvas_screen = RECT{vx, vy, vx + vw, vy + vh};
  g.doc_ext = doc;
  g.canvas_cb = cb;
  g.canvas_ctx = ctx;
  std::vector<screenshot::snap::Candidate>().swap(g.chain);
  g.chain_index = 0;
  g.sel = RECT{0, 0, 0, 0};
  g.tool = -1;
  g.hover = CMD_NONE;
  g.cursor_inside = false;
  g.panning = false;
  g.diag = Diagnostics{};
  g.diag.backend_used = "canvas";

  g.view = gui::canvas_view::View{};
  g.view.cw = w;
  g.view.ch = h;
  g.view.vw = vw;
  g.view.vh = vh;
  gui::canvas_view::fit_width(g.view);
  // 对准会话当前拼接的位置（focus_row = 0 时等价于从顶部开始）。
  if (focus_row > 0) gui::canvas_view::scroll_to_row(g.view, focus_row);

  ::ShowWindow(g.hwnd, SW_SHOW);
  g.diag.activated = activate_self();
  if (!g.diag.activated) {
    show_toast("前台程序是管理员权限，点一下标注窗口即可用键盘操作", false);
  }
  ::InvalidateRect(g.hwnd, nullptr, FALSE);
  return true;
}

bool begin_pin_edit(const void* bgra, int w, int h, POINT screen_pos, int display_w, int display_h,
                    const Options& opt, PinEditFinish cb, void* ctx, std::string& error) {
  error.clear();
  if (g.active) {
    error = "截图已在进行中";
    return false;
  }
  if (bgra == nullptr || w < 8 || h < 8) {
    error = "贴图为空";
    return false;
  }
  g.opt = opt;
  g.color = opt.color;
  g.thickness = opt.thickness;
  if (!ensure_class()) {
    error = "注册覆盖层窗口类失败";
    return false;
  }

  const int disp_w = std::max(8, display_w > 0 ? display_w : w);
  const int disp_h = std::max(8, display_h > 0 ? display_h : h);
  // 操作栏贴底需要额外高度（按钮 30 + 内边距 8×2 + 与内容之间的间隔）。
  const int bar_reserve = scaled(64);
  const int win_w = std::max(disp_w, scaled(560));
  const int win_h = disp_h + bar_reserve;

  // 夹进虚屏：编辑器开在屏幕外等于点不到。
  const int vxl = ::GetSystemMetrics(SM_XVIRTUALSCREEN);
  const int vyt = ::GetSystemMetrics(SM_YVIRTUALSCREEN);
  const int vxr = vxl + ::GetSystemMetrics(SM_CXVIRTUALSCREEN);
  const int vyb = vyt + ::GetSystemMetrics(SM_CYVIRTUALSCREEN);
  int x = screen_pos.x;
  int y = screen_pos.y;
  if (x + win_w > vxr) x = vxr - win_w;
  if (y + win_h > vyb) y = vyb - win_h;
  if (x < vxl) x = vxl;
  if (y < vyt) y = vyt;

  g.hwnd = ::CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST, kClass, L"贴图编辑", WS_POPUP, x, y,
                             win_w, win_h, nullptr, nullptr, ::GetModuleHandleW(nullptr), nullptr);
  if (g.hwnd == nullptr) {
    error = "创建贴图编辑窗口失败";
    return false;
  }

  // 自有可变缓冲（裁切会重分配）。
  g.pin_edit_pixels.resize(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u);
  std::memcpy(g.pin_edit_pixels.data(), bgra,
              static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u);
  g.active = true;
  g.editing = true;
  g.canvas_mode = true;
  g.pin_edit_mode = true;
  g.canvas_px = g.pin_edit_pixels.data();
  g.canvas_w = w;
  g.canvas_h = h;
  g.canvas_pitch = w * 4;
  g.canvas_screen = RECT{x, y, x + win_w, y + win_h};
  g.doc = am::Doc{};
  g.doc_ext = nullptr;
  g.canvas_cb = nullptr;
  g.canvas_ctx = nullptr;
  g.pin_edit_cb = cb;
  g.pin_edit_ctx = ctx;
  g.crop_mode = false;
  g.crop_dragging = false;
  g.crop_handle = sm::Handle::None;
  g.crop_rect = sm::RectI{};
  std::vector<State::CropSnapshot>().swap(g.crop_history);
  std::vector<screenshot::snap::Candidate>().swap(g.chain);
  g.chain_index = 0;
  g.sel = RECT{0, 0, 0, 0};
  g.tool = -1;
  g.hover = CMD_NONE;
  g.cursor_inside = false;
  g.panning = false;
  g.diag = Diagnostics{};
  g.diag.backend_used = "pin";

  // 视图：贴图按当前显示尺寸铺在窗口左上，zoom = 显示尺寸 / 原图尺寸；底部留出操作栏高度。
  g.view = gui::canvas_view::View{};
  g.view.cw = w;
  g.view.ch = h;
  g.view.vw = win_w;
  g.view.vh = win_h;
  g.view.zoom = static_cast<double>(disp_w) / static_cast<double>(w);
  if (g.view.zoom < cv::kMinZoom) g.view.zoom = cv::kMinZoom;
  if (g.view.zoom > cv::kMaxZoom) g.view.zoom = cv::kMaxZoom;
  g.view.pan_x = 0;
  g.view.pan_y = 0;
  cv::clamp_pan(g.view);

  ::ShowWindow(g.hwnd, SW_SHOW);
  g.diag.activated = activate_self();
  if (!g.diag.activated) {
    show_toast("前台程序是管理员权限，点一下编辑窗口即可用键盘操作", false);
  }
  ::InvalidateRect(g.hwnd, nullptr, FALSE);
  return true;
}

bool active() { return g.active; }

HWND hwnd() { return g.hwnd; }

void set_finish_callback(FinishCallback cb, void* ctx) {
  g.cb = cb;
  g.cb_ctx = ctx;
}

const Diagnostics& diagnostics() { return g.diag; }

void teardown() {
  if (g.hwnd != nullptr) ::DestroyWindow(g.hwnd);
  release_resources();
}

void debug_render_glyphs(void* gfx, float x, float y, float cell) {
  auto* graphics = static_cast<Gdiplus::Graphics*>(gfx);  // 别叫 g：会遮蔽文件级的 g（C4459）
  if (graphics == nullptr) return;
  graphics->SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
  // 按工具条真实视觉次序画：指针 + 11 工具（shot_toolbar_order.h），再接右侧动作按钮。
  // 颜色（20..28）与线宽（30..34）不是字形，跳过。
  int col = 0;
  auto draw_slot = [&](int slot) {
    const RectF rect(x + static_cast<float>(col) * cell, y, cell, cell);
    draw_glyph(*graphics, slot, rect, Color{255, 255, 255, 255});
    ++col;
  };
  draw_slot(kOverlaySlotPointer);
  for (int i = 0; i < shot_toolbar::kBarOrderCount; ++i) {
    const int target = shot_toolbar::bar_order_at(i);
    if (target != shot_toolbar::kPointer) draw_slot(kOverlaySlotToolFirst + target);
  }
  draw_slot(kOverlaySlotUndo);
  draw_slot(kOverlaySlotRedo);
  draw_slot(kOverlaySlotClose);
  draw_slot(kOverlaySlotSave);
  draw_slot(kOverlaySlotPin);
  draw_slot(kOverlaySlotCopy);
}

}  // namespace gui::screenshot_overlay
