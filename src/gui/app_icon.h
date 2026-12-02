// 应用图标：单一加载入口，给窗口类、WM_SETICON、托盘三处共用。
// 资源 (IDI_APP_ICON) 由 src/app.rc 嵌入多分辨率 .ico，
// 这里只是按需取尺寸，调用方负责 DestroyIcon。
#pragma once

#include <windows.h>

namespace gui {
namespace app_icon {

// 从 exe 资源加载指定像素尺寸的图标。cx=0 表示取系统默认（LR_DEFAULTSIZE）。
// 返回 HICON，调用方用 DestroyIcon 释放；失败返回 nullptr。
HICON load(int cx);

// 按当前显示器 DPI 选尺寸（任务栏/托盘用）：
//   < 120dpi   -> 16
//   < 144dpi   -> 20
//   < 192dpi   -> 24
//   >= 192dpi  -> 32
// 避免 4K 上用 32px 资源被放大发糊，又避免小尺寸上用 256 浪费。
int tray_size_for_dpi(unsigned dpi);

// 给定像素尺寸，用 Windows 标准公式选最接近的图标资源尺寸：
// 让系统帮我们做最近邻选取（16/24/32/48/64/128/256 都已嵌入）。
int best_loaded_size(int requested_px);

}  // namespace app_icon
}  // namespace gui
