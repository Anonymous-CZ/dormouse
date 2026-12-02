#include "gui/app_icon.h"

#include "resource.h"

namespace gui {
namespace app_icon {

HICON load(int cx) {
  HINSTANCE h = GetModuleHandleW(nullptr);
  // LR_DEFAULTCOLOR + LR_SHARED 仅在 cx==0 / 使用系统默认尺寸时合理。
  // 我们每次只借用一份（HICON 用完 DestroyIcon），所以不开 LR_SHARED：
  // 共享句柄不可 DestroyIcon 释放，会立刻引用计数错乱。
  DWORD flags = LR_DEFAULTCOLOR;
  if (cx == 0) {
    flags |= LR_DEFAULTSIZE;
  }
  return static_cast<HICON>(LoadImageW(
      h, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON, cx, cx, flags));
}

int tray_size_for_dpi(unsigned dpi) {
  // 与 Windows 自身 SM_CXICON / SM_CXSMICON 在各档 DPI 下的取值对齐：
  // 96 / 120 / 144 / 192 / >192 = 32 / 40 / 48 / 64 / 64。
  if (dpi >= 192) return 32;
  if (dpi >= 144) return 24;
  if (dpi >= 120) return 20;
  return 16;
}

int best_loaded_size(int requested_px) {
  // 资源里嵌入的尺寸：16/24/32/48/64/128/256。LR_DEFAULTSIZE 已经在 cx==0
  // 时帮我们取系统默认；这里只在调用方传非 0 期望值时做"找最接近"。
  constexpr int kAvail[] = {16, 24, 32, 48, 64, 128, 256};
  int best = kAvail[0];
  int best_diff = (requested_px - best) * (requested_px - best);
  for (int s : kAvail) {
    int d = (requested_px - s) * (requested_px - s);
    if (d < best_diff) {
      best = s;
      best_diff = d;
    }
  }
  return best;
}

}  // namespace app_icon
}  // namespace gui
