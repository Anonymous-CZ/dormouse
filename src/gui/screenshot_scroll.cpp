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

#include "gui/debug_log.h"
#include "gui/overlays.h"
#include "gui/runtime.h"
#include "gui/screenshot_naming.h"
#include "gui/theme.h"
#include "screenshot/capture.h"
#include "screenshot/image_io.h"
#include "screenshot/stitch.h"

namespace gui::screenshot_scroll {

namespace {

constexpr UINT kTimerTick = 1;
constexpr int kTickMs = 30;
constexpr int kTickQuietMs = 120;
constexpr int kQuietLimit = 12;
constexpr UINT_PTR kHotSave = 0x5000;    // Enter
constexpr UINT_PTR kHotCancel = 0x5001;  // Esc

constexpr int kBarH = 40;      // 提示条高（逻辑像素）
constexpr int kBarW = 480;     // 提示条宽（逻辑像素）
constexpr int kViewW = 140;    // 缩略图条宽（逻辑像素）
constexpr int kThumbMaxRows = 4000;  // 缩略图行上限（预览条放得下的量）

const wchar_t* kScrollClass = L"dormouse.screenshot_scroll";

struct Session {
  bool on = false;
  RECT sel{};
  int w = 0;
  int h = 0;
  POINT frame_origin{0, 0};  // frame 窗口在虚屏中的原点（绘制偏移用）
  HWND frame = nullptr;
  HWND bar = nullptr;
  HWND view = nullptr;
  screenshot::stitch::State st{};
  std::vector<uint32_t> frame_buf;  // 最近一帧（w*h BGRA）
  std::vector<uint32_t> thumb;      // 缩略图（tw × trows，0x00RRGGBB）
  int tw = 0;
  int trows = 0;
  int tcap = 0;
  int quiet = 0;  // 连续无变化 tick 数
  Options opt{};
  bool saving = false;  // 保存进行中（防 Enter 连按）
  // 提示条 / 预览条几何（绘制与命中共用一份）。
  int bar_w = 0;
  int bar_h = 0;
  int view_w = 0;
  int view_h = 0;
  Gdiplus::Rect bar_btn;  // 保存按钮命中区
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
  if (!grab_frame()) return;
  const bool changed = screenshot::stitch::stitch_frame(g.st, g.frame_buf.data());
  if (changed) {
    g.quiet = 0;
    thumb_update();
    invalidate_bar();
    invalidate_view();
  } else if (++g.quiet == kQuietLimit) {
    ::SetTimer(g.frame, kTimerTick, kTickQuietMs, nullptr);
  }
}

// ── 保存 / 取消 ──

// 收尾只认 frame：它的 WM_DESTROY 会连带销毁 bar / view（见 scroll_proc）。
// 曾经这里只销毁 frame 而把 bar / view 的句柄直接置空 —— 结果每次会话结束都会在屏幕上
// 留下一块「已拼接 N 行」的提示条和一个缩略图条，永久不被回收。
void finish_session() {
  if (g.frame != nullptr && ::IsWindow(g.frame)) ::DestroyWindow(g.frame);
}

void do_save() {
  if (g.saving || !g.on) return;
  g.saving = true;
  ::KillTimer(g.frame, kTimerTick);

  // 补上扣住的页脚，再落盘。
  screenshot::stitch::stitch_finish(g.st);
  const int w = g.w;
  const int rows = g.st.rows;
  if (rows <= g.h) {
    gui::toast_queue().push("长截图内容太少，已取消", Tone::Neutral);
    g.saving = false;
    finish_session();
    return;
  }

  const std::wstring target = screenshot::image_io::resolve_target(g.opt.save_dir,
                                                                   g.opt.name_template,
                                                                   g.opt.format);
  std::string error;
  const bool saved = screenshot::image_io::save_bgra(
      target, g.st.canvas.data(), w, rows, w * 4, g.opt.format, g.opt.jpeg_quality, error);
  bool copied = false;
  std::string copy_error;
  if (saved || g.opt.also_save) {
    copied = screenshot::image_io::copy_bgra(nullptr, g.st.canvas.data(), w, rows, w * 4,
                                             copy_error);
  }
  if (saved && copied) {
    gui::toast_queue().push("长截图已保存并复制：" + to_utf8(target), Tone::Success);
  } else if (saved) {
    gui::toast_queue().push("长截图已保存（剪贴板写入失败：" + copy_error + "）", Tone::Caution);
  } else if (copied) {
    gui::toast_queue().push("已复制，但保存失败：" + error, Tone::Danger);
  } else {
    gui::toast_queue().push("长截图保存失败：" + (error.empty() ? copy_error : error), Tone::Danger);
  }
  g.saving = false;
  finish_session();
}

void do_cancel() {
  if (!g.on) return;
  if (g.st.rows > g.h) {
    const std::wstring msg = L"已拼接 " + std::to_wstring(g.st.rows) + L" 行，放弃？";
    const int btn = ::MessageBoxW(g.frame, msg.c_str(), L"长截图", MB_YESNO | MB_ICONQUESTION);
    if (btn != IDYES) return;
  }
  finish_session();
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

void draw_bar(HDC dc) {
  Gdiplus::Graphics gfx(dc);
  const int w = g.bar_w;
  const int h = g.bar_h;
  const Gdiplus::Color bg(235, 30, 30, 40);
  const Gdiplus::Color edge(255, 80, 84, 96);
  const Gdiplus::Color warn(255, 255, 152, 80);
  const Gdiplus::Color note(255, 184, 188, 200);
  const Gdiplus::Color accent(255, 79, 195, 247);
  const Gdiplus::Color accent_text(255, 30, 30, 34);

  Gdiplus::SolidBrush bg_brush(bg);
  gfx.FillRectangle(&bg_brush, 0, 0, w, h);
  Gdiplus::Pen edge_pen(edge, 1.0f);
  gfx.DrawRectangle(&edge_pen, Gdiplus::Rect(0, 0, w - 1, h - 1));

  // 状态文字
  std::wstring text;
  Gdiplus::Color color = note;
  if (g.st.lost) {
    text = L"滚得太快了，往回滚一点";
    color = warn;
  } else if (g.st.full) {
    text = L"已达最大长度（Enter 保存 / Esc 取消）";
  } else if (g.st.rows <= g.h) {
    text = L"滚动页面拼接，Enter 保存 / Esc 取消";
  } else {
    text = L"已拼接 " + std::to_wstring(g.st.rows) + L" 行 · Enter 保存 / Esc 取消";
  }
  Gdiplus::Font font(L"Microsoft YaHei UI", 13.0f * dpi_scale(), Gdiplus::FontStyleRegular,
                     Gdiplus::UnitPixel);
  Gdiplus::SolidBrush text_brush(color);
  Gdiplus::StringFormat fmt;
  fmt.SetAlignment(Gdiplus::StringAlignmentNear);
  fmt.SetLineAlignment(Gdiplus::StringAlignmentCenter);
  gfx.DrawString(text.c_str(), -1, &font,
                 Gdiplus::PointF(static_cast<Gdiplus::REAL>(scaled(12)), 0.0f), &fmt, &text_brush);

  // 保存按钮（右侧）
  const int bw = scaled(64);
  const int bh = scaled(28);
  const int bx = w - scaled(12) - bw;
  const int by = (h - bh) / 2;
  const bool disabled = g.st.lost || g.st.full;
  Gdiplus::SolidBrush btn_brush(disabled ? note : accent);
  gfx.FillRectangle(&btn_brush, bx, by, bw, bh);
  Gdiplus::SolidBrush btn_text_brush(disabled ? Gdiplus::Color(235, 60, 62, 70) : accent_text);
  Gdiplus::Font btn_font(L"Microsoft YaHei UI", 12.0f * dpi_scale(), Gdiplus::FontStyleRegular,
                         Gdiplus::UnitPixel);
  fmt.SetAlignment(Gdiplus::StringAlignmentCenter);
  gfx.DrawString(L"保存", -1, &btn_font,
                 Gdiplus::RectF(static_cast<Gdiplus::REAL>(bx), static_cast<Gdiplus::REAL>(by),
                                static_cast<Gdiplus::REAL>(bw), static_cast<Gdiplus::REAL>(bh)),
                 &fmt, &btn_text_brush);
  g.bar_btn = Gdiplus::Rect(bx, by, bw, bh);
}

void draw_view(HDC dc) {
  const int w = g.view_w;
  const int h = g.view_h;
  Gdiplus::Graphics gfx(dc);
  Gdiplus::SolidBrush bg(Gdiplus::Color(235, 30, 30, 40));
  gfx.FillRectangle(&bg, 0, 0, w, h);

  const int shown = std::min(g.trows, h);
  if (shown > 0 && !g.thumb.empty()) {
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = g.tw;
    bi.bmiHeader.biHeight = -shown;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    ::SetDIBitsToDevice(dc, 0, 0, g.tw, shown, 0, 0, 0, shown, g.thumb.data(), &bi, DIB_RGB_COLORS);
  }
  // 当前视口位置标记（画布 pos 行处一条主题色线）
  if (!g.st.lost && g.st.rows > 0 && g.trows > 0) {
    const int y = static_cast<int>(static_cast<double>(g.st.pos) * g.trows / g.st.rows);
    if (y >= 0 && y < h) {
      Gdiplus::Pen pen(Gdiplus::Color(255, 79, 195, 247), 2.0f);
      gfx.DrawLine(&pen, 0.0f, static_cast<Gdiplus::REAL>(y), static_cast<Gdiplus::REAL>(w),
                   static_cast<Gdiplus::REAL>(y));
    }
  }
  // 高度读数
  std::wstring label = std::to_wstring(g.st.rows) + L" px";
  Gdiplus::Font font(L"Microsoft YaHei UI", 11.0f * dpi_scale(), Gdiplus::FontStyleRegular,
                     Gdiplus::UnitPixel);
  Gdiplus::SolidBrush brush(Gdiplus::Color(255, 184, 188, 200));
  Gdiplus::StringFormat fmt;
  fmt.SetAlignment(Gdiplus::StringAlignmentCenter);
  fmt.SetLineAlignment(Gdiplus::StringAlignmentCenter);
  gfx.DrawString(label.c_str(), -1, &font,
                 Gdiplus::RectF(0.0f, static_cast<Gdiplus::REAL>(h - scaled(18)),
                                static_cast<Gdiplus::REAL>(w), static_cast<Gdiplus::REAL>(scaled(16))),
                 &fmt, &brush);
}

// ── 窗口过程 ──

LRESULT CALLBACK scroll_proc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
  // 会话期间键盘必须留给正在滚动的页面：点提示条上的「保存」、或点到选区外的边框，
  // 都不能把激活权抢过来。抢走的后果不是「界面闪一下」——WM_MOUSEWHEEL 发给
  // **前台/焦点窗口**，焦点一落到本进程，滚轮就再也到不了页面，用户看到的是
  // 「长截图打开了，但怎么滚都没反应」（3.33.1 修的正是这个）。
  if (m == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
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
  if (h == g.bar && m == WM_LBUTTONUP) {
    const POINT p{static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp))};
    if (g.bar_btn.Contains(p.x, p.y)) {
      do_save();
    }
    return 0;
  }
  if (h == g.frame) {
    switch (m) {
      case WM_HOTKEY:
        if (wp == kHotSave) do_save();
        if (wp == kHotCancel) do_cancel();
        return 0;
      case WM_TIMER:
        if (wp == kTimerTick) tick();
        return 0;
      case WM_DESTROY: {
        ::UnregisterHotKey(h, kHotSave);
        ::UnregisterHotKey(h, kHotCancel);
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
        g.saving = false;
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
  // 自身永不出现在抓屏里（会话持续抓屏，没有「先抓后画」可依赖）。
  ::SetWindowDisplayAffinity(g.frame, WDA_EXCLUDEFROMCAPTURE);
  // Enter/Esc 走系统热键：会话是模态操作，期间 Enter=保存、Esc=取消，
  // 与页面文本输入互斥（滚动用滚轮不受影响）。
  if (!::RegisterHotKey(g.frame, kHotSave, 0, VK_RETURN)) {
    error = "保存热键（Enter）注册失败，可能被别的程序占用";
    return false;
  }
  if (!::RegisterHotKey(g.frame, kHotCancel, 0, VK_ESCAPE)) {
    ::UnregisterHotKey(g.frame, kHotSave);
    error = "取消热键（Esc）注册失败，可能被别的程序占用";
    return false;
  }

  // 提示条：选区下方，空间不够翻到上方，再不够塞进选区内部（覆盖层锚定同款回退）。
  const int gap = scaled(8);
  const int bar_w = std::min(scaled(kBarW), g.w);
  const int bar_h = scaled(kBarH);
  int bar_x = sel.left;
  int bar_y = sel.bottom + gap;
  if (bar_y + bar_h > vr.bottom) bar_y = sel.top - gap - bar_h;
  if (bar_y < vr.top) bar_y = sel.top + (g.h - bar_h) / 2;
  g.bar_w = bar_w;
  g.bar_h = bar_h;
  g.bar_btn = Gdiplus::Rect();
  // 提示条要收点击（保存按钮），所以不加 WS_EX_TRANSPARENT；NOACTIVATE 保证点了也不抢焦点。
  g.bar = ::CreateWindowExW(kFloatEx, kScrollClass, L"", WS_POPUP, bar_x, bar_y, bar_w, bar_h,
                            nullptr, nullptr, nullptr, nullptr);
  if (g.bar == nullptr) {
    error = "长截图提示条创建失败";
    return false;
  }
  ::SetWindowDisplayAffinity(g.bar, WDA_EXCLUDEFROMCAPTURE);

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
  ::SetWindowDisplayAffinity(g.view, WDA_EXCLUDEFROMCAPTURE);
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
  g.tw = std::max(scaled(kViewW) - scaled(12), 8);
  g.tcap = kThumbMaxRows;
  g.thumb.assign(static_cast<std::size_t>(g.tw) * g.tcap, 0);
  g.trows = 0;
  g.quiet = 0;
  g.saving = false;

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
  // 诊断行：`fg_self=1` 说明激活权落到了本进程的会话窗口上 —— 那正是「长截图开着却
  // 滚不动」的成因（WM_MOUSEWHEEL 只发给前台/焦点窗口）。修复后这里应恒为 0。
  {
    const HWND fg = ::GetForegroundWindow();
    const int fg_self = (fg != nullptr && (fg == g.frame || fg == g.bar || fg == g.view)) ? 1 : 0;
    char line[96];
    std::snprintf(line, sizeof(line), "scroll begin sel=%ldx%ld fg_self=%d",
                  static_cast<long>(g.w), static_cast<long>(g.h), fg_self);
    debug_log::append(L"screenshot.log", line);
  }
  g.on = true;
  gui::toast_queue().push("长截图：滚动页面拼接，Enter 保存 / Esc 取消", Tone::Neutral);
  gui::runtime::invalidate();
  return true;
}

void end() {
  if (g.frame != nullptr && ::IsWindow(g.frame)) ::DestroyWindow(g.frame);
}

bool active() { return g.on; }
HWND hwnd() { return g.frame; }

}  // namespace gui::screenshot_scroll
