// 当前 DPI 与逻辑/物理坐标换算。
//
// 约定：GUI 层**一律使用 96-DPI 逻辑单位**书写布局（现有几百个硬编码像素常量
// 因此一个都不用改），只在与 Win32 打交道的地方换算成物理像素：
//   - 窗口尺寸 / WM_GETMINMAXINFO / SetWindowPos      : 逻辑 → 物理
//   - 鼠标坐标（GET_X_LPARAM 是物理像素）→ 命中测试    : 物理 → 逻辑
//   - 客户区尺寸（GetClientRect 是物理像素）→ 布局计算 : 物理 → 逻辑
// GDI+ 侧的缩放由 window.cpp 的一次 ScaleTransform 统一完成。
#pragma once

#include <windows.h>

namespace gui {
namespace dpi {

// 当前缩放系数（dpi / 96）。UI 线程专用。
float scale();

// 当前 DPI（已夹取到 [48, 480]）。
unsigned current();

// 逻辑 → 物理 / 物理 → 逻辑，见文件头注释。
int to_physical(float logical);
float to_logical(int physical);

// 依据窗口重新查询 DPI。窗口创建后、WM_DPICHANGED、以及 on_paint 入口调用。
// 返回 true 表示 DPI 相对上次发生了变化（调用方据此做缓存失效）。
bool refresh(HWND hwnd);

// 调试用：强制指定 DPI（--force-dpi=），传 0 恢复自动。
// 用于在 1080p 机器上验证 2 倍缩放下的一切几何与命中行为。
void set_forced(unsigned dpi);

}  // namespace dpi
}  // namespace gui
