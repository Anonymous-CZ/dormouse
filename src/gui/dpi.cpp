// 当前 DPI 与逻辑/物理坐标换算（实现）。
#include "gui/dpi.h"

#include "gui/dpi_math.h"

namespace gui {
namespace dpi {

namespace {

unsigned g_dpi = dpi_math::kBaseDpi;
unsigned g_forced = 0;

// 查询窗口所在显示器的 DPI。
// GetDpiForWindow 失败（返回 0，理论上不该发生）时回落到系统 DPI，再回落到 96。
unsigned query(HWND hwnd) {
  if (hwnd) {
    const UINT raw = ::GetDpiForWindow(hwnd);
    if (raw != 0) return dpi_math::clamp_dpi(static_cast<unsigned>(raw));
  }
  const UINT sys = ::GetDpiForSystem();
  if (sys != 0) return dpi_math::clamp_dpi(static_cast<unsigned>(sys));
  return dpi_math::kBaseDpi;
}

}  // namespace

unsigned current() { return g_forced ? g_forced : g_dpi; }

float scale() { return dpi_math::scale_from_dpi(current()); }

int to_physical(float logical) { return dpi_math::to_physical(logical, scale()); }

float to_logical(int physical) { return dpi_math::to_logical(physical, scale()); }

bool refresh(HWND hwnd) {
  const unsigned next = query(hwnd);
  if (next == g_dpi) return false;
  g_dpi = next;
  return true;
}

void set_forced(unsigned dpi) {
  // 0 = 取消强制；否则夹取后生效。
  g_forced = dpi ? dpi_math::clamp_dpi(dpi) : 0;
}

}  // namespace dpi
}  // namespace gui
