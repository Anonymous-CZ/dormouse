// 抓屏实现（GDI 主链路 + DXGI 可选后端）。头文件里有 WHY，这里只记踩坑点。
#include "screenshot/capture.h"

#include <algorithm>
#include <atomic>
#include <cstring>

#include "gui/screenshot_math.h"
#include "screenshot/capture_dxgi.h"

namespace screenshot {
namespace {

// DXGI 失败后的冷却截止时间（GetTickCount64）。0 = 没有冷却。
//
// 为什么需要：DXGI 在部分环境（提权窗口前台、受保护内容、驱动不支持）会以**超时**的方式
// 失败，每次白白等 100~400ms。用户体感就是「按了快捷键要等一秒才出画面」，甚至因为等太久
// 以为没生效又按了一次。失败一次后 10 分钟内直接走 GDI，截图回到即时；
// 用户手动重选 DXGI（截图页）或点「重新探测」会清掉冷却，重新给一次机会。
std::atomic<int64_t> g_dxgi_cooldown_until{0};
constexpr int64_t kDxgiCooldownMs = 10 * 60 * 1000;

// shcore!GetDpiForMonitor 动态取：为一个 DPI 查询去链 shcore.lib 不值得（本工程对
// 第三方依赖极保守，连 WIC 都是能不引就不引），而它只在 Win8.1+ 存在，
// 静态导入会让老系统直接起不来。
using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);

GetDpiForMonitorFn get_dpi_for_monitor_fn() {
  static GetDpiForMonitorFn fn = []() -> GetDpiForMonitorFn {
    HMODULE mod = ::LoadLibraryExW(L"shcore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (mod == nullptr) return nullptr;
    return reinterpret_cast<GetDpiForMonitorFn>(::GetProcAddress(mod, "GetDpiForMonitor"));
  }();
  return fn;
}

struct EnumCtx {
  std::vector<RECT> rects;
  std::vector<UINT> dpi;
  std::vector<std::wstring> devices;
};

BOOL CALLBACK enum_monitor(HMONITOR mon, HDC /*dc*/, LPRECT /*rc*/, LPARAM lp) {
  auto* ctx = reinterpret_cast<EnumCtx*>(lp);
  MONITORINFOEXW mi{};
  mi.cbSize = sizeof(mi);
  if (!::GetMonitorInfoW(mon, &mi)) return TRUE;

  ctx->rects.push_back(mi.rcMonitor);
  ctx->devices.push_back(std::wstring(mi.szDevice));

  UINT dpi_x = 96;
  UINT dpi_y = 96;
  if (GetDpiForMonitorFn fn = get_dpi_for_monitor_fn()) {
    // MDT_EFFECTIVE_DPI = 0（shellscalingapi.h 的枚举值；这里避免为它引头文件）。
    if (FAILED(fn(mon, 0, &dpi_x, &dpi_y)) || dpi_x == 0) dpi_x = 96;
  } else {
    dpi_x = 96;
  }
  ctx->dpi.push_back(dpi_x);
  return TRUE;
}

bool enumerate(EnumCtx& ctx) {
  ctx = EnumCtx{};
  if (!::EnumDisplayMonitors(nullptr, nullptr, enum_monitor, reinterpret_cast<LPARAM>(&ctx))) {
    return false;
  }
  return !ctx.rects.empty();
}

RECT intersect_rect(const RECT& a, const RECT& b) {
  RECT r{};
  r.left = std::max(a.left, b.left);
  r.top = std::max(a.top, b.top);
  r.right = std::min(a.right, b.right);
  r.bottom = std::min(a.bottom, b.bottom);
  if (r.right < r.left) r.right = r.left;
  if (r.bottom < r.top) r.bottom = r.top;
  return r;
}

int64_t area_of(const RECT& r) {
  const int64_t w = static_cast<int64_t>(r.right) - r.left;
  const int64_t h = static_cast<int64_t>(r.bottom) - r.top;
  return (w > 0 && h > 0) ? w * h : 0;
}

bool create_dib(Snapshot& s, int vw, int vh, std::string& error) {
  BITMAPINFO bi{};
  bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bi.bmiHeader.biWidth = vw;
  // 负高度 = 自顶向下。用「底部朝上的 DIB」会让所有像素寻址都要做一次 y 翻转，
  // 而 DIB 传给 GDI+ Bitmap 时还要再声明一次翻转 —— 三次翻转里错一次就是上下颠倒。
  bi.bmiHeader.biHeight = -vh;
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  bi.bmiHeader.biCompression = BI_RGB;

  void* bits = nullptr;
  s.dib = ::CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
  if (s.dib == nullptr || bits == nullptr) {
    error = "创建虚屏 DIB 失败（显存/内存不足？）";
    return false;
  }
  s.bits = static_cast<uint8_t*>(bits);
  s.pitch = vw * 4;
  s.mem_dc = ::CreateCompatibleDC(nullptr);
  if (s.mem_dc == nullptr) {
    error = "创建内存 DC 失败";
    return false;
  }
  s.old_dib = ::SelectObject(s.mem_dc, s.dib);
  // 异形多屏布局里虚屏存在空洞；DIB 默认是黑的，显式清零一次以便放大镜取到确定的 0。
  std::memset(s.bits, 0, static_cast<std::size_t>(s.pitch) * static_cast<std::size_t>(vh));
  return true;
}

// GDI 逐屏抓取。screen_dc 用 GetDC(NULL) 取一次、循环复用（每次取都要过一遍
// 显示驱动，多屏时这部分开销并不小）。
void grab_gdi(Snapshot& s, const EnumCtx& ctx, const RECT& virt,
              const std::vector<bool>* skip = nullptr) {
  HDC screen_dc = ::GetDC(nullptr);
  if (screen_dc == nullptr) return;
  for (std::size_t i = 0; i < ctx.rects.size(); ++i) {
    if (skip != nullptr && i < skip->size() && (*skip)[i]) continue;
    const RECT& rc = ctx.rects[i];
    MonitorTile& tile = s.tiles[i];
    tile.from_dxgi = false;
    if (!::BitBlt(s.mem_dc, rc.left - virt.left, rc.top - virt.top, rc.right - rc.left,
                  rc.bottom - rc.top, screen_dc, rc.left, rc.top, SRCCOPY | CAPTUREBLT)) {
      // 单屏失败不影响其它屏：保留黑色区域，继续抓下一块。
      continue;
    }
    // 指回 DIB 内部（tile 只借用 Snapshot 的内存，不单独分配）。
    tile.bits = s.bits + static_cast<std::size_t>(rc.top - virt.top) * s.pitch +
                static_cast<std::size_t>(rc.left - virt.left) * 4;
  }
  ::GdiFlush();
  ::ReleaseDC(nullptr, screen_dc);
}

}  // namespace

bool take(const std::string& backend, Snapshot& out, std::string& error) {
  free_snapshot(out);
  error.clear();

  EnumCtx ctx;
  if (!enumerate(ctx)) {
    error = "枚举显示器失败（当前会话可能没有交互桌面）";
    return false;
  }

  // 联合矩形一律走纯逻辑层（RECT 的字段序是 left/top/right/bottom，RectI 是 x/y/w/h，
  // **不能** reinterpret_cast —— 那会把 right/bottom 当成宽高读出去）。
  std::vector<gui::screenshot_math::RectI> rects;
  rects.reserve(ctx.rects.size());
  for (const RECT& rc : ctx.rects) {
    rects.push_back(gui::screenshot_math::RectI{static_cast<int>(rc.left),
                                                static_cast<int>(rc.top),
                                                static_cast<int>(rc.right - rc.left),
                                                static_cast<int>(rc.bottom - rc.top)});
  }
  const gui::screenshot_math::RectI vb =
      gui::screenshot_math::virtual_bounds(rects.data(), static_cast<int>(rects.size()));
  const RECT virt{vb.x, vb.y, vb.right(), vb.bottom()};
  const int vx = vb.x;
  const int vy = vb.y;

  out.vx = vb.x;
  out.vy = vb.y;
  out.vw = vb.w;
  out.vh = vb.h;
  out.tiles.assign(ctx.rects.size(), MonitorTile{});
  for (std::size_t i = 0; i < ctx.rects.size(); ++i) {
    out.tiles[i].rc = ctx.rects[i];
    out.tiles[i].pitch = out.vw * 4;
    out.tiles[i].scale = static_cast<float>(ctx.dpi[i]) / 96.0f;
    out.tiles[i].device = ctx.devices[i];
  }

  const int64_t started = static_cast<int64_t>(::GetTickCount64());
  if (!create_dib(out, out.vw, out.vh, error)) {
    free_snapshot(out);
    return false;
  }

  const bool want_dxgi = (backend == "dxgi");
  bool dxgi_ok = false;
  std::vector<bool> dxgi_done(ctx.rects.size(), false);
  const int64_t now_ticks = static_cast<int64_t>(::GetTickCount64());
  const bool dxgi_cooling = now_ticks < g_dxgi_cooldown_until.load(std::memory_order_relaxed);
  if (want_dxgi && dxgi_cooling) {
    out.backend_error = "DXGI 上次失败，本次直接用 GDI（在截图页重选「极速（DXGI）」可重试）";
  } else if (want_dxgi) {
    std::string dxgi_error;
    dxgi_ok = dxgi::capture(virt, out.bits, out.pitch, ctx.rects, dxgi_done, dxgi_error);
    if (dxgi_ok) {
      bool all = true;
      for (std::size_t i = 0; i < ctx.rects.size(); ++i) {
        out.tiles[i].from_dxgi = dxgi_done[i];
        if (dxgi_done[i]) {
          const RECT& rc = ctx.rects[i];
          out.tiles[i].bits = out.bits + static_cast<std::size_t>(rc.top - vy) * out.pitch +
                              static_cast<std::size_t>(rc.left - vx) * 4;
        } else {
          all = false;
        }
      }
      out.from_dxgi = all;
      if (!all) {
        // 部分块 DXGI 拿不到：**只补那几块**，其余保留 GPU 抓到的原样
        // （全屏重抓会让已成功的块白抓一次，多屏 4K 下就是几十毫秒）。
        grab_gdi(out, ctx, virt, &dxgi_done);
        out.backend_error = dxgi_error.empty() ? "部分显示器无法用 DXGI 复制，已用 GDI 补齐"
                                              : (dxgi_error + "，已用 GDI 补齐");
        // 全黑的那块同样算失败：进入冷却，别让每次截图都为它白等一次超时。
        g_dxgi_cooldown_until.store(now_ticks + kDxgiCooldownMs, std::memory_order_relaxed);
      }
    } else {
      out.backend_error = dxgi_error.empty() ? "DXGI 抓屏失败（原因未知），已回退 GDI"
                                             : (dxgi_error + "，已回退 GDI");
      // 进入冷却：下一次截图直接走 GDI，不再为必然失败的 DXGI 白等 100~400ms。
      g_dxgi_cooldown_until.store(now_ticks + kDxgiCooldownMs, std::memory_order_relaxed);
    }
  }

  // DXGI 没成（或没被要求）→ GDI 补齐。这里**无条件重抓全部屏**而不是只补缺口：
  // 半屏 DXGI 半屏 GDI 的画面在色彩管理上会有可见差异（HDR 屏尤其明显），
  // 一张截图里出现两种色偏比多花 20ms 糟糕得多。
  if (!dxgi_ok) {
    grab_gdi(out, ctx, virt);
    out.from_dxgi = false;
  }

  // 空洞检测：显示器面积之和 < 虚屏面积即存在覆盖不到的区域（异形多屏布局）。
  int64_t covered = 0;
  for (const RECT& rc : ctx.rects) covered += area_of(rc);
  out.gaps = covered < area_of(virt);

  out.grab_ms = static_cast<int64_t>(::GetTickCount64()) - started;
  out.valid = true;
  return true;
}

void free_snapshot(Snapshot& s) {
  if (s.mem_dc != nullptr) {
    if (s.old_dib != nullptr) ::SelectObject(s.mem_dc, s.old_dib);
    ::DeleteDC(s.mem_dc);
    s.mem_dc = nullptr;
  }
  s.old_dib = nullptr;
  if (s.dib != nullptr) {
    ::DeleteObject(s.dib);
    s.dib = nullptr;
  }
  s.bits = nullptr;
  s.pitch = 0;
  std::vector<MonitorTile>().swap(s.tiles);  // clear() 不归还容量：大屏多屏清单也要真正释放
  s.vx = s.vy = s.vw = s.vh = 0;
  s.valid = false;
  s.from_dxgi = false;
  s.gaps = false;
  s.grab_ms = 0;
  std::string().swap(s.backend_error);
}

uint32_t pixel_at(const Snapshot& s, int x, int y) {
  if (s.empty()) return 0;
  if (x < s.vx || y < s.vy || x >= s.vx + s.vw || y >= s.vy + s.vh) return 0;
  const std::size_t off = static_cast<std::size_t>(y - s.vy) * static_cast<std::size_t>(s.pitch) +
                          static_cast<std::size_t>(x - s.vx) * 4u;
  uint32_t bgra = 0;
  std::memcpy(&bgra, s.bits + off, sizeof(bgra));
  // DIB 的字节序是 B,G,R,A → 读成 uint32 在 x86 上就是 0xAARRGGBB。
  return bgra & 0x00FFFFFFu;
}

void copy_rect(const Snapshot& s, const RECT& r, void* dst, int dst_pitch) {
  if (dst == nullptr) return;
  const int w = static_cast<int>(r.right) - r.left;
  const int h = static_cast<int>(r.bottom) - r.top;
  if (w <= 0 || h <= 0 || dst_pitch < w * 4) return;

  auto* out = static_cast<uint8_t*>(dst);
  if (s.empty()) {
    std::memset(out, 0, static_cast<std::size_t>(dst_pitch) * static_cast<std::size_t>(h));
    return;
  }
  const RECT full = s.rect();
  const RECT inter = intersect_rect(r, full);
  for (int y = 0; y < h; ++y) {
    auto* row = out + static_cast<std::size_t>(y) * static_cast<std::size_t>(dst_pitch);
    const int sy = static_cast<int>(r.top) + y;
    std::memset(row, 0, static_cast<std::size_t>(w) * 4u);
    if (sy < inter.top || sy >= inter.bottom) continue;
    const int x1 = std::max(static_cast<int>(inter.left), static_cast<int>(r.left));
    const int x2 = std::min(static_cast<int>(inter.right), static_cast<int>(r.right));
    if (x2 <= x1) continue;
    const auto* src = reinterpret_cast<const uint32_t*>(
                          s.bits + static_cast<std::size_t>(sy - s.vy) * static_cast<std::size_t>(s.pitch)) +
                      (x1 - s.vx);
    std::memcpy(row + static_cast<std::size_t>(x1 - r.left) * 4u, src,
                static_cast<std::size_t>(x2 - x1) * 4u);
  }
}

RECT virtual_rect() {
  std::vector<RECT> rects;
  if (!monitor_rects(rects)) return RECT{0, 0, 0, 0};
  RECT v = rects[0];
  for (const RECT& rc : rects) {
    v.left = std::min(v.left, rc.left);
    v.top = std::min(v.top, rc.top);
    v.right = std::max(v.right, rc.right);
    v.bottom = std::max(v.bottom, rc.bottom);
  }
  return v;
}

bool monitor_rects(std::vector<RECT>& out) {
  EnumCtx ctx;
  if (!enumerate(ctx)) {
    out.clear();
    return false;
  }
  out = ctx.rects;
  return true;
}

bool dxgi_available(std::string& reason) { return dxgi::available(reason); }

void clear_dxgi_cooldown() { g_dxgi_cooldown_until.store(0, std::memory_order_relaxed); }

}  // namespace screenshot
