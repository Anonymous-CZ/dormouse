// 贴图窗口实现。头文件写清了分工与交互，这里记实现上的取舍。
#include "gui/pin_window.h"

#include <objbase.h>
#include <windows.h>
#include <windowsx.h>

#include <gdiplus.h>

#include <algorithm>
#include <cstring>
#include <cmath>
#include <memory>
#include <vector>

#include "gui/ui_ids.h"
#include "gui/widgets.h"
#include "gui/theme.h"
#include "screenshot/capture.h"
#include "screenshot/image_io.h"

namespace gui::pin_window {
namespace {

const wchar_t* kClass = L"dormouse_pin";
constexpr int kMinZoomPercent = 20;
constexpr int kMaxZoomPercent = 400;

struct Pin {
  HWND hwnd = nullptr;
  int index = 0;
  // 自顶向下 BGRA（原图，不随缩放变化）。两条所有权路径二选一：
  // pixels8 来自普通复制 / 剪贴板字节缓冲，pixels32 来自长截图的 uint32 输出；
  // 接管调用方缓冲区后不再整图复制一份。
  std::vector<uint8_t> pixels8;
  std::vector<uint32_t> pixels32;
  int w = 0;
  int h = 0;
  int zoom_percent = 100;
  int alpha = 100;
  bool topmost = true;
  bool show_border = true;
  bool dragging = false;
  bool hover = false;
  bool edit_mode = false;  // 是否正在就地编辑（菜单勾选状态）
  POINT drag_origin{};
  RECT drag_start{};
  std::unique_ptr<Gdiplus::Bitmap> bitmap;
  HDC mem_dc = nullptr;
  HBITMAP mem_bmp = nullptr;
  int mem_w = 0;
  int mem_h = 0;

  uint8_t* bytes() {
    return !pixels8.empty() ? pixels8.data() : reinterpret_cast<uint8_t*>(pixels32.data());
  }
  const uint8_t* bytes() const {
    return !pixels8.empty() ? pixels8.data() : reinterpret_cast<const uint8_t*>(pixels32.data());
  }
};

std::vector<Pin*> g_pins;
int g_next_index = 0;
EditCallback g_edit_cb = nullptr;
void* g_edit_ctx = nullptr;

Pin* find_pin(HWND hwnd) {
  for (Pin* p : g_pins) {
    if (p != nullptr && p->hwnd == hwnd) return p;
  }
  return nullptr;
}

Pin* find_index(int index) {
  for (Pin* p : g_pins) {
    if (p != nullptr && p->index == index) return p;
  }
  return nullptr;
}

void release_backbuffer(Pin* pin) {
  if (pin->mem_dc != nullptr) {
    if (pin->mem_bmp != nullptr) ::DeleteObject(::SelectObject(pin->mem_dc, pin->mem_bmp));
    ::DeleteDC(pin->mem_dc);
    pin->mem_dc = nullptr;
  }
  pin->mem_bmp = nullptr;
  pin->mem_w = 0;
  pin->mem_h = 0;
}

void destroy_pin(Pin* pin) {
  if (pin == nullptr) return;
  if (pin->hwnd != nullptr) ::DestroyWindow(pin->hwnd);
}

void paint(Pin* pin) {
  PAINTSTRUCT ps{};
  HDC hdc = ::BeginPaint(pin->hwnd, &ps);
  RECT rc{};
  ::GetClientRect(pin->hwnd, &rc);
  const int w = rc.right - rc.left;
  const int h = rc.bottom - rc.top;
  if (w <= 0 || h <= 0) {
    ::EndPaint(pin->hwnd, &ps);
    return;
  }

  if (pin->mem_dc == nullptr || w > pin->mem_w || h > pin->mem_h) {
    release_backbuffer(pin);
    pin->mem_dc = ::CreateCompatibleDC(hdc);
    if (pin->mem_dc != nullptr) pin->mem_bmp = ::CreateCompatibleBitmap(hdc, w, h);
    if (pin->mem_dc == nullptr || pin->mem_bmp == nullptr) {
      release_backbuffer(pin);
      ::EndPaint(pin->hwnd, &ps);
      return;
    }
    ::SelectObject(pin->mem_dc, pin->mem_bmp);
    pin->mem_w = w;
    pin->mem_h = h;
  }

  {
    Gdiplus::Graphics gfx(pin->mem_dc);
    gfx.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    gfx.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
    if (pin->bitmap) {
      gfx.DrawImage(pin->bitmap.get(), Gdiplus::Rect(0, 0, w, h));
    }
    // 3.42.x：边框改为「启用即常显」，不再只随鼠标悬停出现（用户反馈悬停才出现像缺陷）。
    if (pin->show_border) {
      Gdiplus::Pen pen(Gdiplus::Color(255, 0x00, 0x93, 0xF9), 2.0f);
      gfx.DrawRectangle(&pen, 1, 1, w - 3, h - 3);
    }
  }
  ::BitBlt(hdc, 0, 0, w, h, pin->mem_dc, 0, 0, SRCCOPY);
  ::EndPaint(pin->hwnd, &ps);
}

void apply_region(Pin* pin, int w, int h) {
  HRGN region = ::CreateRoundRectRgn(0, 0, w + 1, h + 1, 10, 10);
  if (region != nullptr) ::SetWindowRgn(pin->hwnd, region, TRUE);  // 成功后 region 归系统所有
}

// 订阅一次「光标离开」（3.24.0）。Windows 只在鼠标**移动**时发 WM_MOUSEMOVE，光标走了不会
// 自己通知；不订阅 TME_LEAVE 的话 hover 一旦置真就再也不回退，边框会一直挂着。一次订阅只
// 对应一次离开，所以每次置真 / 每次离开后都要重新订阅。
void track_mouse_leave(HWND hwnd) {
  TRACKMOUSEEVENT tme{};
  tme.cbSize = sizeof(tme);
  tme.dwFlags = TME_LEAVE;
  tme.hwndTrack = hwnd;
  ::TrackMouseEvent(&tme);
}

void resize_to_zoom(Pin* pin, bool keep_center) {
  if (pin->hwnd == nullptr) return;
  RECT rc{};
  ::GetWindowRect(pin->hwnd, &rc);
  const int cx = (rc.left + rc.right) / 2;
  const int cy = (rc.top + rc.bottom) / 2;
  const int w = std::max(8, pin->w * pin->zoom_percent / 100);
  const int h = std::max(8, pin->h * pin->zoom_percent / 100);
  int x = keep_center ? cx - w / 2 : rc.left;
  int y = keep_center ? cy - h / 2 : rc.top;
  ::SetWindowPos(pin->hwnd, pin->topmost ? HWND_TOPMOST : HWND_NOTOPMOST, x, y, w, h,
                 SWP_NOACTIVATE);
  apply_region(pin, w, h);
  ::InvalidateRect(pin->hwnd, nullptr, FALSE);
}

void set_alpha(Pin* pin, int alpha) {
  pin->alpha = std::clamp(alpha, 10, 100);
  ::SetLayeredWindowAttributes(pin->hwnd, 0, static_cast<BYTE>(pin->alpha * 255 / 100), LWA_ALPHA);
}

// ── 自绘右键菜单（3.42.x）──
//
// 原生 TrackPopupMenu 是系统样式，不跟随本程序主题（暗色下是一块突兀的浅色菜单）。
// 这里改用自绘的 WS_POPUP 小窗 + GDI+ 双缓冲：颜色全部取 current_palette()，与主窗口
// / 快捷面板一致；支持勾选（恒置顶 / 编辑）、悬停高亮、Esc / 点外部关闭、上下键 + Enter。
// 返回选中的命令号（0 = 取消）。
struct MenuItem {
  int id = 0;
  std::wstring label;
  bool checked = false;
  bool separator = false;
  bool enabled = true;
};

struct MenuState {
  const std::vector<MenuItem>* items = nullptr;
  int hover = -1;
  int result = 0;
  bool open = false;
  float scale = 1.0f;
  float width = 0.0f;  // 逻辑尺寸
  float height = 0.0f;
  std::vector<float> row_y;
  std::vector<float> row_h;
  HDC mem_dc = nullptr;
  HBITMAP mem_bmp = nullptr;
  HBITMAP mem_old = nullptr;
  int mem_w = 0;
  int mem_h = 0;
};
MenuState g_menu;

const wchar_t* kMenuClass = L"dormouse_pin_menu";

std::string w2u(const std::wstring& w) {
  if (w.empty()) return std::string();
  const int n = ::WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0,
                                      nullptr, nullptr);
  std::string out(static_cast<std::size_t>(n), '\0');
  ::WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), out.data(), n, nullptr,
                        nullptr);
  return out;
}

// 取某个窗口所在屏的 DPI 缩放。优先 GetDpiForWindow，老系统回退到主屏 DPI。
float dpi_scale_for(HWND hwnd) {
  using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
  HMODULE user32 = ::GetModuleHandleW(L"user32.dll");
  if (user32 != nullptr) {
    auto fn = reinterpret_cast<GetDpiForWindowFn>(
        reinterpret_cast<void*>(::GetProcAddress(user32, "GetDpiForWindow")));
    if (fn != nullptr) {
      const UINT dpi = fn(hwnd);
      if (dpi > 0) return static_cast<float>(dpi) / 96.0f;
    }
  }
  HDC dc = ::GetDC(nullptr);
  const int dpi = dc != nullptr ? ::GetDeviceCaps(dc, LOGPIXELSX) : 96;
  if (dc != nullptr) ::ReleaseDC(nullptr, dc);
  return dpi > 0 ? static_cast<float>(dpi) / 96.0f : 1.0f;
}

constexpr float kMenuRowH = 30.0f;
constexpr float kMenuSepH = 9.0f;
constexpr float kMenuPadY = 6.0f;
constexpr float kMenuCheckW = 26.0f;
constexpr float kMenuPadX = 12.0f;
constexpr float kMenuRadius = 8.0f;

void menu_layout() {
  g_menu.row_y.clear();
  g_menu.row_h.clear();
  float y = kMenuPadY;
  float w = 150.0f;
  for (const MenuItem& it : *g_menu.items) {
    const float h = it.separator ? kMenuSepH : kMenuRowH;
    g_menu.row_y.push_back(y);
    g_menu.row_h.push_back(h);
    y += h;
    if (!it.separator) {
      const float tw = measure_text(w2u(it.label), 5);
      w = std::max(w, tw + kMenuCheckW + kMenuPadX * 2.0f + 16.0f);
    }
  }
  g_menu.height = y + kMenuPadY;
  g_menu.width = w;
}

int menu_row_at(float lx, float ly) {
  (void)lx;
  for (std::size_t i = 0; i < g_menu.row_y.size(); ++i) {
    if (ly >= g_menu.row_y[i] && ly < g_menu.row_y[i] + g_menu.row_h[i]) {
      const MenuItem& it = (*g_menu.items)[i];
      if (it.separator || !it.enabled) return -1;
      return static_cast<int>(i);
    }
  }
  return -1;
}

void menu_release_mem() {
  if (g_menu.mem_dc != nullptr) {
    if (g_menu.mem_old != nullptr) ::SelectObject(g_menu.mem_dc, g_menu.mem_old);
    if (g_menu.mem_bmp != nullptr) ::DeleteObject(g_menu.mem_bmp);
    ::DeleteDC(g_menu.mem_dc);
    g_menu.mem_dc = nullptr;
  }
  g_menu.mem_bmp = nullptr;
  g_menu.mem_old = nullptr;
  g_menu.mem_w = 0;
  g_menu.mem_h = 0;
}

void menu_paint(HWND hwnd) {
  PAINTSTRUCT ps{};
  HDC hdc = ::BeginPaint(hwnd, &ps);
  RECT rc{};
  ::GetClientRect(hwnd, &rc);
  const int W = rc.right - rc.left;
  const int H = rc.bottom - rc.top;
  if (W <= 0 || H <= 0 || g_menu.items == nullptr) {
    ::EndPaint(hwnd, &ps);
    return;
  }
  if (g_menu.mem_dc == nullptr || W > g_menu.mem_w || H > g_menu.mem_h) {
    menu_release_mem();
    g_menu.mem_dc = ::CreateCompatibleDC(hdc);
    g_menu.mem_bmp = ::CreateCompatibleBitmap(hdc, W, H);
    if (g_menu.mem_dc != nullptr && g_menu.mem_bmp != nullptr) {
      g_menu.mem_old = static_cast<HBITMAP>(::SelectObject(g_menu.mem_dc, g_menu.mem_bmp));
      g_menu.mem_w = W;
      g_menu.mem_h = H;
    } else {
      menu_release_mem();
      ::EndPaint(hwnd, &ps);
      return;
    }
  }
  {
    Gdiplus::Graphics gfx(g_menu.mem_dc);
    gfx.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    if (g_menu.scale >= 1.5f) {
      gfx.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAlias);
    } else {
      gfx.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);
    }
    gfx.ScaleTransform(g_menu.scale, g_menu.scale);
    const Palette& p = current_palette();
    const RectF card(0.5f, 0.5f, g_menu.width - 1.0f, g_menu.height - 1.0f);
    fill_rounded_safe(&gfx, card, p.surface_card, kMenuRadius);
    draw_rounded_stroke(&gfx, card, p.stroke_card, kMenuRadius, 1.0f);
    for (std::size_t i = 0; i < g_menu.items->size(); ++i) {
      const MenuItem& it = (*g_menu.items)[i];
      const float y = g_menu.row_y[i];
      const float h = g_menu.row_h[i];
      if (it.separator) {
        const float sy = y + h * 0.5f;
        draw_rounded_stroke(&gfx, RectF(kMenuPadX, sy, g_menu.width - kMenuPadX * 2.0f, 1.0f),
                            p.stroke_card, 0.0f, 1.0f);
        continue;
      }
      const RectF row(4.0f, y, g_menu.width - 8.0f, h);
      if (g_menu.hover == static_cast<int>(i)) {
        fill_rounded_safe(&gfx, row, p.control_hover, 5.0f);
      }
      if (it.checked) {
        draw_text(&gfx, "\xE2\x9C\x93", kMenuPadX, y, 5, p.accent, true, h);
      }
      draw_text(&gfx, w2u(it.label), kMenuPadX + kMenuCheckW, y, 5,
                it.enabled ? p.text_primary : p.text_disabled, true, h);
    }
  }
  ::BitBlt(hdc, 0, 0, W, H, g_menu.mem_dc, 0, 0, SRCCOPY);
  ::EndPaint(hwnd, &ps);
}

int menu_selectable_step(int from, int dir) {
  const int n = static_cast<int>(g_menu.items->size());
  if (n == 0) return -1;
  int i = from;
  for (int guard = 0; guard < n; ++guard) {
    i += dir;
    if (i < 0) i = n - 1;
    if (i >= n) i = 0;
    const MenuItem& it = (*g_menu.items)[i];
    if (!it.separator && it.enabled) return i;
  }
  return -1;
}

LRESULT CALLBACK menu_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
  switch (msg) {
    case WM_ERASEBKGND:
      return 1;
    case WM_PAINT:
      menu_paint(hwnd);
      return 0;
    case WM_MOUSEACTIVATE:
      return MA_ACTIVATE;
    case WM_MOUSEMOVE: {
      const float lx = static_cast<float>(GET_X_LPARAM(lParam)) / g_menu.scale;
      const float ly = static_cast<float>(GET_Y_LPARAM(lParam)) / g_menu.scale;
      const int row = menu_row_at(lx, ly);
      if (row != g_menu.hover) {
        g_menu.hover = row;
        ::InvalidateRect(hwnd, nullptr, FALSE);
      }
      return 0;
    }
    case WM_LBUTTONUP: {
      const float lx = static_cast<float>(GET_X_LPARAM(lParam)) / g_menu.scale;
      const float ly = static_cast<float>(GET_Y_LPARAM(lParam)) / g_menu.scale;
      RECT crc{};
      ::GetClientRect(hwnd, &crc);
      if (GET_X_LPARAM(lParam) < 0 || GET_Y_LPARAM(lParam) < 0 ||
          GET_X_LPARAM(lParam) >= crc.right || GET_Y_LPARAM(lParam) >= crc.bottom) {
        g_menu.open = false;
        return 0;
      }
      const int row = menu_row_at(lx, ly);
      if (row >= 0) g_menu.result = (*g_menu.items)[static_cast<std::size_t>(row)].id;
      g_menu.open = false;
      return 0;
    }
    case WM_KEYDOWN: {
      if (wParam == VK_ESCAPE) {
        g_menu.open = false;
        return 0;
      }
      if (wParam == VK_DOWN) {
        g_menu.hover = menu_selectable_step(g_menu.hover, 1);
        ::InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }
      if (wParam == VK_UP) {
        g_menu.hover = menu_selectable_step(g_menu.hover, -1);
        ::InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }
      if (wParam == VK_RETURN && g_menu.hover >= 0) {
        g_menu.result = (*g_menu.items)[static_cast<std::size_t>(g_menu.hover)].id;
        g_menu.open = false;
        return 0;
      }
      return 0;
    }
    case WM_ACTIVATE:
      if (LOWORD(wParam) == WA_INACTIVE) g_menu.open = false;
      return 0;
    default:
      break;
  }
  return ::DefWindowProcW(hwnd, msg, wParam, lParam);
}

bool ensure_menu_class() {
  static bool registered = false;
  if (registered) return true;
  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  wc.style = CS_DROPSHADOW;
  wc.lpfnWndProc = menu_proc;
  wc.hInstance = ::GetModuleHandleW(nullptr);
  wc.hCursor = ::LoadCursorW(nullptr, (LPCWSTR)IDC_ARROW);
  wc.lpszClassName = kMenuClass;
  if (!::RegisterClassExW(&wc) && ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;
  registered = true;
  return true;
}

// 弹出自绘菜单并返回选中命令号（0 = 取消）。阻塞到菜单关闭（与 TrackPopupMenu 同语义）。
int run_popup_menu(HWND owner, POINT screen_pt, const std::vector<MenuItem>& items) {
  if (items.empty() || !ensure_menu_class()) return 0;
  g_menu = MenuState{};
  g_menu.items = &items;
  g_menu.scale = dpi_scale_for(owner);
  menu_layout();
  const int w = std::max(1, static_cast<int>(std::lround(g_menu.width * g_menu.scale)));
  const int h = std::max(1, static_cast<int>(std::lround(g_menu.height * g_menu.scale)));

  int x = screen_pt.x;
  int y = screen_pt.y;
  if (const HMONITOR mon = ::MonitorFromPoint(screen_pt, MONITOR_DEFAULTTONEAREST)) {
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (::GetMonitorInfoW(mon, &mi)) {
      const RECT& work = mi.rcWork;
      if (x + w > work.right) x = work.right - w;
      if (y + h > work.bottom) y = screen_pt.y - h;  // 下方放不下就翻到光标上方
      if (x < work.left) x = work.left;
      if (y < work.top) y = work.top;
    }
  }

  HWND hwnd = ::CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST, kMenuClass, L"", WS_POPUP, x, y, w,
                                h, owner, nullptr, ::GetModuleHandleW(nullptr), nullptr);
  if (hwnd == nullptr) return 0;
  const int d2 = static_cast<int>(kMenuRadius * g_menu.scale * 2);
  HRGN region = ::CreateRoundRectRgn(0, 0, w + 1, h + 1, d2, d2);
  if (region != nullptr) ::SetWindowRgn(hwnd, region, TRUE);
  g_menu.open = true;
  g_menu.hover = -1;
  ::ShowWindow(hwnd, SW_SHOW);
  ::SetCapture(hwnd);
  ::SetForegroundWindow(hwnd);
  ::SetFocus(hwnd);
  ::InvalidateRect(hwnd, nullptr, FALSE);

  MSG msg{};
  while (g_menu.open && ::GetMessageW(&msg, nullptr, 0, 0) > 0) {
    ::TranslateMessage(&msg);
    ::DispatchMessageW(&msg);
  }
  if (::GetCapture() == hwnd) ::ReleaseCapture();
  ::DestroyWindow(hwnd);
  menu_release_mem();
  const int result = g_menu.result;
  g_menu = MenuState{};
  return result;
}

// 右键菜单：先拼菜单项，再走自绘弹出。命令号与之前完全一致（复用 kPinSlot*）。
void show_menu(Pin* pin) {
  std::vector<MenuItem> items;
  MenuItem edit;
  edit.id = pin_cmd(pin->index, kPinSlotEdit);
  edit.label = L"编辑图片";
  edit.checked = pin->edit_mode;
  items.push_back(edit);

  items.push_back(MenuItem{0, L"", false, true, true});

  MenuItem copy;
  copy.id = pin_cmd(pin->index, kPinSlotCopy);
  copy.label = L"复制";
  items.push_back(copy);
  MenuItem save;
  save.id = pin_cmd(pin->index, kPinSlotSave);
  save.label = L"另存为…";
  items.push_back(save);

  items.push_back(MenuItem{0, L"", false, true, true});

  MenuItem top;
  top.id = pin_cmd(pin->index, kPinSlotTopmost);
  top.label = L"恒置顶";
  top.checked = pin->topmost;
  items.push_back(top);
  MenuItem border;
  border.id = pin_cmd(pin->index, kPinSlotBorder);
  border.label = L"高亮边框";
  border.checked = pin->show_border;
  items.push_back(border);
  MenuItem reset;
  reset.id = pin_cmd(pin->index, kPinSlotReset);
  reset.label = L"恢复 100%";
  items.push_back(reset);
  MenuItem adown;
  adown.id = pin_cmd(pin->index, kPinSlotAlphaDown);
  adown.label = L"更透明";
  items.push_back(adown);
  MenuItem aup;
  aup.id = pin_cmd(pin->index, kPinSlotAlphaUp);
  aup.label = L"更不透明";
  items.push_back(aup);

  items.push_back(MenuItem{0, L"", false, true, true});

  MenuItem close;
  close.id = pin_cmd(pin->index, kPinSlotClose);
  close.label = L"关闭";
  items.push_back(close);
  MenuItem closeall;
  closeall.id = pin_cmd(pin->index, kPinSlotCloseAll);
  closeall.label = L"关闭全部";
  items.push_back(closeall);

  POINT pt{};
  ::GetCursorPos(&pt);
  const UINT cmd = static_cast<UINT>(run_popup_menu(pin->hwnd, pt, items));
  if (cmd == 0) return;
  const int index = pin_index_of(static_cast<int>(cmd));
  const int slot = pin_slot_of(static_cast<int>(cmd));
  Pin* target = find_index(index);
  if (target == nullptr) return;
  switch (slot) {
    case kPinSlotEdit:
      if (g_edit_cb != nullptr) g_edit_cb(g_edit_ctx, target->index);
      break;
    case kPinSlotCopy: {
      std::string error;
      screenshot::image_io::copy_bgra(target->hwnd, target->bytes(), target->w, target->h,
                                      target->w * 4, error);
      break;
    }
    case kPinSlotSave: {
      const std::wstring suggested =
          screenshot::image_io::default_path(screenshot::image_io::pictures_dir(), 0,
                                             screenshot::image_io::Format::Png);
      const std::wstring path = screenshot::image_io::ask_save_path(
          target->hwnd, suggested, screenshot::image_io::Format::Png);
      if (!path.empty()) {
        std::string error;
        screenshot::image_io::save_bgra(path, target->bytes(), target->w, target->h, target->w * 4,
                                        screenshot::image_io::Format::Png, 90, error);
      }
      break;
    }
    case kPinSlotTopmost:
      target->topmost = !target->topmost;
      ::SetWindowPos(target->hwnd, target->topmost ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
      break;
    case kPinSlotBorder:
      target->show_border = !target->show_border;
      ::InvalidateRect(target->hwnd, nullptr, FALSE);
      break;
    case kPinSlotReset:
      target->zoom_percent = 100;
      resize_to_zoom(target, true);
      break;
    case kPinSlotAlphaDown:
      set_alpha(target, target->alpha - 10);
      break;
    case kPinSlotAlphaUp:
      set_alpha(target, target->alpha + 10);
      break;
    case kPinSlotClose:
      destroy_pin(target);
      break;
    case kPinSlotCloseAll:
      close_all();
      break;
    default:
      break;
  }
}

LRESULT CALLBACK pin_wndproc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
  Pin* pin = reinterpret_cast<Pin*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));

  switch (msg) {
    case WM_NCCREATE: {
      auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
      ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
      return TRUE;
    }
    case WM_ERASEBKGND:
      return 1;
    case WM_PAINT:
      if (pin != nullptr) paint(pin);
      return 0;
    case WM_MOUSEMOVE: {
      if (pin == nullptr) break;
      if (!pin->hover) {
        pin->hover = true;
        track_mouse_leave(hwnd);
        ::InvalidateRect(hwnd, nullptr, FALSE);
        ::SetCursor(::LoadCursorW(nullptr, (LPCWSTR)IDC_SIZEALL));
      }
      if (pin->dragging) {
        POINT pt{};
        ::GetCursorPos(&pt);
        ::SetWindowPos(hwnd, pin->topmost ? HWND_TOPMOST : HWND_NOTOPMOST,
                       pin->drag_start.left + (pt.x - pin->drag_origin.x),
                       pin->drag_start.top + (pt.y - pin->drag_origin.y), 0, 0,
                       SWP_NOSIZE | SWP_NOACTIVATE);
      }
      return 0;
    }
    case WM_MOUSELEAVE:
      if (pin == nullptr) break;
      // 拖动期间光标能移出窗口（SetCapture 收着鼠标消息）。这时**既不收边框也不要重新订阅**：
      // 光标此刻就在窗外，TrackMouseEvent(TME_LEAVE) 会立刻再投一条 WM_MOUSELEAVE，来回自我
      // 触发成死循环。收尾交给 WM_LBUTTONUP（按光标位置重算一次）。
      if (pin->dragging) return 0;
      if (pin->hover) {
        pin->hover = false;
        ::InvalidateRect(hwnd, nullptr, FALSE);
      }
      return 0;
    case WM_SETCURSOR:
      if (LOWORD(lParam) == HTCLIENT && pin != nullptr) {
        ::SetCursor(::LoadCursorW(nullptr, (LPCWSTR)IDC_SIZEALL));
        return TRUE;
      }
      break;
    case WM_LBUTTONDOWN:
      if (pin == nullptr) break;
      pin->dragging = true;
      ::GetCursorPos(&pin->drag_origin);
      ::GetWindowRect(hwnd, &pin->drag_start);
      ::SetCapture(hwnd);
      ::SetForegroundWindow(hwnd);
      return 0;
    case WM_LBUTTONUP:
      if (pin == nullptr) break;
      pin->dragging = false;
      ::ReleaseCapture();
      // 拖动收尾时重算一次悬停：拖动期间那次 WM_MOUSELEAVE 被上面吞掉了（也可能光标出了窗又
      // 回来，把订阅吃没了），这里按光标真实位置对齐。只在光标**仍在窗内**时重新订阅 ——
      // 在窗外调 TrackMouseEvent(TME_LEAVE) 会立刻回一条 WM_MOUSELEAVE。
      {
        POINT pt{};
        ::GetCursorPos(&pt);
        RECT rc{};
        ::GetWindowRect(hwnd, &rc);
        const bool inside = ::PtInRect(&rc, pt) != FALSE;
        if (inside) track_mouse_leave(hwnd);
        if (inside != pin->hover) {
          pin->hover = inside;
          ::InvalidateRect(hwnd, nullptr, FALSE);
        }
      }
      return 0;
    case WM_LBUTTONDBLCLK:
      destroy_pin(pin);
      return 0;
    case WM_RBUTTONUP:
      if (pin != nullptr) show_menu(pin);
      return 0;
    case WM_MOUSEWHEEL: {
      if (pin == nullptr) return 0;
      const int delta = static_cast<short>(HIWORD(wParam));
      const bool ctrl = (::GetKeyState(VK_CONTROL) & 0x8000) != 0;
      if (ctrl) {
        set_alpha(pin, pin->alpha + (delta > 0 ? 5 : -5));
      } else {
        const int step = delta > 0 ? 10 : -10;
        pin->zoom_percent = std::clamp(pin->zoom_percent + step, kMinZoomPercent, kMaxZoomPercent);
        resize_to_zoom(pin, true);
      }
      return 0;
    }
    case WM_KEYDOWN:
      if (wParam == VK_ESCAPE) {
        destroy_pin(pin);
        return 0;
      }
      break;
    case WM_DESTROY: {
      if (pin != nullptr) {
        g_pins.erase(std::remove(g_pins.begin(), g_pins.end(), pin), g_pins.end());
        release_backbuffer(pin);
        delete pin;
        ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
      }
      return 0;
    }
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
  wc.style = CS_DBLCLKS;
  wc.lpfnWndProc = pin_wndproc;
  wc.hInstance = ::GetModuleHandleW(nullptr);
  wc.hCursor = ::LoadCursorW(nullptr, (LPCWSTR)IDC_ARROW);
  wc.lpszClassName = kClass;
  if (!::RegisterClassExW(&wc) && ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;
  registered = true;
  return true;
}

bool pin_slot_available(std::string& error) {
  if (!ensure_class()) {
    error = "注册贴图窗口类失败";
    return false;
  }
  if (static_cast<int>(g_pins.size()) >= kPinMaxWindows) {
    error = "贴图数量已达上限（32 张）";
    return false;
  }
  return true;
}

// 接管已经填好像素的 Pin 并建窗。像素存储由调用方按字节或 uint32 向量准备好，
// 这里不再复制；失败时 unique_ptr 负责释放。
bool create_pin(std::unique_ptr<Pin> pin, int w, int h, POINT screen_pos, const Options& opt,
                std::string& error) {
  pin->w = w;
  pin->h = h;
  pin->bitmap = std::make_unique<Gdiplus::Bitmap>(w, h, w * 4, PixelFormat32bppRGB,
                                                  pin->bytes());
  if (pin->bitmap->GetLastStatus() != Gdiplus::Ok) {
    error = "创建贴图位图失败";
    return false;
  }
  pin->alpha = std::clamp(opt.alpha, 10, 100);
  pin->topmost = opt.topmost;
  pin->show_border = opt.show_border;
  pin->index = g_next_index++;

  // 夹进虚屏：多屏布局里右下角的贴图很容易算到屏幕外，用户会以为「贴图没出来」。
  const RECT virt = screenshot::virtual_rect();
  const int vl = static_cast<int>(virt.left);
  const int vt = static_cast<int>(virt.top);
  const int max_x = std::max(vl, static_cast<int>(virt.right) - w);
  const int max_y = std::max(vt, static_cast<int>(virt.bottom) - h);
  const int x = std::clamp(static_cast<int>(screen_pos.x), static_cast<int>(virt.left), max_x);
  const int y = std::clamp(static_cast<int>(screen_pos.y), static_cast<int>(virt.top), max_y);

  HWND hwnd = ::CreateWindowExW(
      WS_EX_TOOLWINDOW | (pin->topmost ? WS_EX_TOPMOST : 0) | WS_EX_LAYERED, kClass, L"贴图",
      WS_POPUP, x, y, w, h, nullptr, nullptr, ::GetModuleHandleW(nullptr), pin.get());
  if (hwnd == nullptr) {
    error = "创建贴图窗口失败";
    return false;
  }
  pin->hwnd = hwnd;
  ::SetLayeredWindowAttributes(hwnd, 0, static_cast<BYTE>(pin->alpha * 255 / 100), LWA_ALPHA);
  apply_region(pin.get(), w, h);
  // 光标已经在贴图矩形里就先把 hover 置真：首帧 WM_PAINT 才会带边框，不用等用户先动一下鼠标
  // （3.24.0）。贴在别处时保持 false，贴图刚出现就是干净的。
  const RECT pin_rect{x, y, x + w, y + h};
  POINT cursor{};
  ::GetCursorPos(&cursor);
  pin->hover = ::PtInRect(&pin_rect, cursor) != FALSE;

  // 显示与 z 序一起做完（3.23.12）：不用 ShowWindow，而是明确指出落到哪个 z 序带 ——
  // 恒置顶关掉时贴图是普通窗口，ShowWindow 的落点取决于「当时前台是谁」，一旦调用前有窗口
  // 刚被激活（例如关闭恒置顶后从覆盖层里贴图），贴图会正好落在它后面 =「贴图消失」；
  // 用 HWND_TOP 显式抬到非置顶带最上层，置顶时仍走 HWND_TOPMOST。SWP_NOACTIVATE 不抢焦点。
  // 注意：所有需要 pin 的动作（显示 / z 序 / 悬停订阅）都必须在 release() 之前做完 ——
  // 之后智能指针为 nullptr，再读 pin->xxx 就是空指针 + 字段偏移（3.23.12 崩在 0x38 那次）。
  ::SetWindowPos(hwnd, pin->topmost ? HWND_TOPMOST : HWND_TOP, x, y, w, h,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
  if (pin->hover) track_mouse_leave(hwnd);  // 已经在上面了，同样要能收到「离开」
  g_pins.push_back(pin.release());
  return true;
}

}  // namespace

bool show_pin(const void* bgra, int w, int h, int pitch, POINT screen_pos, const Options& opt,
              std::string& error) {
  error.clear();
  if (bgra == nullptr || w <= 0 || h <= 0 || pitch < w * 4) {
    error = "位图参数非法";
    return false;
  }
  if (!pin_slot_available(error)) return false;

  auto pin = std::make_unique<Pin>();
  pin->pixels8.resize(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u);
  for (int y = 0; y < h; ++y) {
    std::memcpy(pin->pixels8.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4u,
                static_cast<const uint8_t*>(bgra) +
                    static_cast<std::size_t>(y) * static_cast<std::size_t>(pitch),
                static_cast<std::size_t>(w) * 4u);
  }
  return create_pin(std::move(pin), w, h, screen_pos, opt, error);
}

bool show_pin_owned(std::vector<uint8_t>&& pixels, int w, int h, POINT screen_pos,
                    const Options& opt, std::string& error) {
  error.clear();
  if (w <= 0 || h <= 0 ||
      pixels.size() != static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u) {
    error = "位图参数非法";
    return false;
  }
  if (!pin_slot_available(error)) return false;
  auto pin = std::make_unique<Pin>();
  pin->pixels8 = std::move(pixels);
  return create_pin(std::move(pin), w, h, screen_pos, opt, error);
}

bool show_pin_owned(std::vector<uint32_t>&& pixels, int w, int h, POINT screen_pos,
                    const Options& opt, std::string& error) {
  error.clear();
  if (w <= 0 || h <= 0 ||
      pixels.size() != static_cast<std::size_t>(w) * static_cast<std::size_t>(h)) {
    error = "位图参数非法";
    return false;
  }
  if (!pin_slot_available(error)) return false;
  auto pin = std::make_unique<Pin>();
  pin->pixels32 = std::move(pixels);
  return create_pin(std::move(pin), w, h, screen_pos, opt, error);
}

bool show_pin_from_clipboard(POINT screen_pos, const Options& opt, std::string& error) {
  error.clear();
  if (!::OpenClipboard(nullptr)) {
    error = "打开剪贴板失败（被其它程序占用）";
    return false;
  }

  std::vector<uint8_t> pixels;
  int w = 0;
  int h = 0;

  // 优先取注册的 "PNG"（保真、带 alpha）；没有再退回 CF_DIB。
  const UINT png_format = ::RegisterClipboardFormatW(L"PNG");
  if (png_format != 0 && ::IsClipboardFormatAvailable(png_format)) {
    HANDLE handle = ::GetClipboardData(png_format);
    if (handle != nullptr) {
      const SIZE_T size = ::GlobalSize(handle);
      const void* src = ::GlobalLock(handle);
      if (src != nullptr && size > 0) {
        HGLOBAL mem = ::GlobalAlloc(GMEM_MOVEABLE, size);
        if (mem != nullptr) {
          void* dst = ::GlobalLock(mem);
          if (dst != nullptr) {
            std::memcpy(dst, src, size);
            ::GlobalUnlock(mem);
            IStream* stream = nullptr;
            if (SUCCEEDED(::CreateStreamOnHGlobal(mem, TRUE, &stream)) && stream != nullptr) {
              Gdiplus::Bitmap bmp(stream);
              if (bmp.GetLastStatus() == Gdiplus::Ok) {
                w = static_cast<int>(bmp.GetWidth());
                h = static_cast<int>(bmp.GetHeight());
                if (w > 0 && h > 0) {
                  Gdiplus::Rect rect(0, 0, w, h);
                  Gdiplus::BitmapData data{};
                  if (bmp.LockBits(&rect, Gdiplus::ImageLockModeRead, PixelFormat32bppRGB, &data) ==
                      Gdiplus::Ok) {
                    pixels.resize(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u);
                    for (int y = 0; y < h; ++y) {
                      std::memcpy(pixels.data() +
                                      static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4u,
                                  static_cast<const uint8_t*>(data.Scan0) +
                                      static_cast<std::size_t>(y) * data.Stride,
                                  static_cast<std::size_t>(w) * 4u);
                    }
                    bmp.UnlockBits(&data);
                  }
                }
              }
              stream->Release();
            }
          } else {
            ::GlobalFree(mem);
          }
        }
      }
      ::GlobalUnlock(handle);
    }
  }

  if (pixels.empty() && ::IsClipboardFormatAvailable(CF_DIB)) {
    HANDLE handle = ::GetClipboardData(CF_DIB);
    if (handle != nullptr) {
      const void* src = ::GlobalLock(handle);
      if (src != nullptr) {
        const auto* bih = static_cast<const BITMAPINFOHEADER*>(src);
        const int bit_count = bih->biBitCount;
        const int src_w = static_cast<int>(bih->biWidth);
        const int src_h = std::abs(static_cast<int>(bih->biHeight));
        const bool bottom_up = bih->biHeight > 0;
        if ((bit_count == 24 || bit_count == 32) && src_w > 0 && src_h > 0) {
          const auto* src_bits = static_cast<const uint8_t*>(src) + sizeof(BITMAPINFOHEADER);
          const int src_stride = ((src_w * bit_count + 31) / 32) * 4;
          pixels.resize(static_cast<std::size_t>(src_w) * static_cast<std::size_t>(src_h) * 4u);
          for (int y = 0; y < src_h; ++y) {
            const int sy = bottom_up ? (src_h - 1 - y) : y;
            const uint8_t* row = src_bits + static_cast<std::size_t>(sy) *
                                                static_cast<std::size_t>(src_stride);
            auto* out = pixels.data() +
                        static_cast<std::size_t>(y) * static_cast<std::size_t>(src_w) * 4u;
            for (int x = 0; x < src_w; ++x) {
              out[x * 4 + 0] = row[x * (bit_count / 8) + 0];
              out[x * 4 + 1] = row[x * (bit_count / 8) + 1];
              out[x * 4 + 2] = row[x * (bit_count / 8) + 2];
              out[x * 4 + 3] = 255;
            }
          }
          w = src_w;
          h = src_h;
        }
        ::GlobalUnlock(handle);
      }
    }
  }
  ::CloseClipboard();

  if (pixels.empty() || w <= 0 || h <= 0) {
    error = "剪贴板里没有图片";
    return false;
  }
  return show_pin_owned(std::move(pixels), w, h, screen_pos, opt, error);
}

void toggle_all_visible() {
  if (g_pins.empty()) return;
  bool any_visible = false;
  for (Pin* pin : g_pins) {
    if (pin != nullptr && ::IsWindowVisible(pin->hwnd)) any_visible = true;
  }
  for (Pin* pin : g_pins) {
    if (pin == nullptr) continue;
    if (any_visible) {
      ::ShowWindow(pin->hwnd, SW_HIDE);
      continue;
    }
    // 重新显示时同样显式指定落哪个 z 序带（理由同 show_pin 的注释）：否则「隐藏全部 → 再显示」
    // 之后，恒置顶关掉的那些贴图可能落在当前前台窗口后面，看着像没显示出来。
    ::SetWindowPos(pin->hwnd, pin->topmost ? HWND_TOPMOST : HWND_TOP, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
  }
}

void close_all() {
  // 遍历期间窗口过程会改写 g_pins，因此先拷一份句柄再逐个销毁。
  std::vector<HWND> handles;
  handles.reserve(g_pins.size());
  for (Pin* pin : g_pins) {
    if (pin != nullptr) handles.push_back(pin->hwnd);
  }
  for (HWND hwnd : handles) ::DestroyWindow(hwnd);
}

int count() { return static_cast<int>(g_pins.size()); }

void teardown() { close_all(); }

void set_edit_callback(EditCallback cb, void* ctx) {
  g_edit_cb = cb;
  g_edit_ctx = ctx;
}

bool take_for_edit(int index, Content& out, std::string& error) {
  error.clear();
  Pin* p = find_index(index);
  if (p == nullptr) {
    error = "贴图不存在";
    return false;
  }
  out.w = p->w;
  out.h = p->h;
  out.pixels.resize(static_cast<std::size_t>(p->w) * static_cast<std::size_t>(p->h) * 4u);
  std::memcpy(out.pixels.data(), p->bytes(), out.pixels.size());
  RECT rc{};
  ::GetWindowRect(p->hwnd, &rc);
  out.pos = POINT{rc.left, rc.top};
  out.zoom_percent = p->zoom_percent;
  out.alpha = p->alpha;
  out.topmost = p->topmost;
  out.show_border = p->show_border;
  p->edit_mode = true;
  ::ShowWindow(p->hwnd, SW_HIDE);  // 编辑期间先藏起来（覆盖层是全屏的，免得在半透明下面露馅）
  return true;
}

bool apply_edit(int index, std::vector<uint8_t>&& pixels, int w, int h) {
  Pin* p = find_index(index);
  if (p == nullptr) return false;
  if (w <= 0 || h <= 0 ||
      pixels.size() != static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u) {
    return false;
  }
  p->pixels8 = std::move(pixels);
  std::vector<uint32_t>().swap(p->pixels32);
  p->w = w;
  p->h = h;
  p->bitmap = std::make_unique<Gdiplus::Bitmap>(w, h, w * 4, PixelFormat32bppRGB, p->bytes());
  if (p->bitmap->GetLastStatus() != Gdiplus::Ok) return false;

  RECT rc{};
  ::GetWindowRect(p->hwnd, &rc);
  p->edit_mode = false;
  const int nw = std::max(8, p->w * p->zoom_percent / 100);
  const int nh = std::max(8, p->h * p->zoom_percent / 100);
  ::SetWindowPos(p->hwnd, p->topmost ? HWND_TOPMOST : HWND_TOP, rc.left, rc.top, nw, nh,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
  apply_region(p, nw, nh);
  ::InvalidateRect(p->hwnd, nullptr, FALSE);
  return true;
}

void cancel_edit(int index) {
  Pin* p = find_index(index);
  if (p == nullptr) return;
  p->edit_mode = false;
  ::SetWindowPos(p->hwnd, p->topmost ? HWND_TOPMOST : HWND_TOP, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

}  // namespace gui::pin_window
