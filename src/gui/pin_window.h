// 贴图 pin（3.23.0）：把一张图钉在屏幕最上层。
//
// 与 sniplite 的 pin.c 同语义，但**降级实现**：每张图一个独立顶层窗口、GDI+ 双缓冲绘制，
// 不做 DirectComposition / 逐窗口的 GPU 纹理。理由与覆盖层一致 —— 本工程只有 GDI+，
// 而贴图的交互频率（拖动、滚轮缩放）远低于截图覆盖层的拖框，双缓冲完全够用。
//
// 生命周期：本模块自己持有像素缓冲（调用方的 Snapshot 一关就释放了）：普通入口复制
// 一份，`show_pin_owned` 直接接管调用方移入的缓冲，两种路径都不依赖外部内存存活。
// teardown() 必须在 GdiplusShutdown 之前调用（每个贴图窗口都持有 GDI+ Bitmap）。
//
// 交互（与 sniplite 一致，用户换工具不必重学）：
//   · 左键拖动移动、滚轮缩放、Ctrl + 滚轮调透明度（10%~100%）；
//   · 双击 / Esc / 右键菜单「关闭」关闭这一张；
//   · 右键菜单：复制、另存为、置顶、恢复 100%、更透明 / 更不透明、关闭全部。
//
// 悬停边框（3.24.0）：鼠标在贴图上时画一圈高亮边框（提示「这块能拖」），由
// Options::show_border 决定画不画。「刚贴上去没有边框、动一下鼠标才出现」的原因有两层：
//   ① 边框判据是 hover，而 hover 只在 WM_MOUSEMOVE 里置真 —— 贴图刚出现在光标**以外**
//      的地方时一条鼠标消息都没有，首帧自然是干净的（这是 hover 语义，不是丢帧）；
//   ② 旧版没订阅 TME_LEAVE，置真后永远收不到「离开」，等于首次碰过就一直挂着边框。
// 现在补齐 TrackMouseEvent(TME_LEAVE) + WM_MOUSELEAVE，并在建窗时按光标位置初始化 hover：
// 「贴在光标下」首帧就带边框，「贴在别处」保持干净，移开又恢复干净。
//
// z 序（3.23.12）：topmost=false 的贴图只是普通窗口，本模块建完就显式抬到非置顶带的最上层
// （HWND_TOP），但它**仍然会被随后被激活的窗口压住**，所以调用方必须守顺序：**先关掉截图
// 覆盖层，再调 show_pin / show_pin_owned**。覆盖层是 TOPMOST 全屏窗口，「关闭恒置顶」时
// 若贴图先建好，覆盖层销毁那一刻 Windows 会把原来的前台窗口重新激活并抬到非置顶带
// 最上层，正好盖在贴图上 ——
// 表现就是「贴图消失」（其实藏在刚被激活的窗口后面）。恒置顶开着时贴图在 TOPMOST 带，永远
// 压得住，所以这个顺序问题只在关掉恒置顶后才暴露。见 screenshot_overlay.cpp 的 finish_pin。
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

namespace gui::pin_window {

struct Options {
  bool topmost = true;      // 「贴图恒置顶」；false 时仍可用右键菜单单张切换（见上面的 z 序）
  bool show_border = true;  // 「贴图显示边框」；false = 悬停也不画（贴图完全干净）
  int alpha = 100;          // 10~100
};

// ── 贴图编辑（3.42.0）──
//
// 右键「编辑…」把这张贴图的像素交给标注编辑器（复用截图全部 11 种工具 + 裁切），
// 完成后写回**当前**贴图。为避免与「新建贴图」混淆，编辑期间原窗口隐藏，完成后
// 用新像素替换并恢复到原位置 / 缩放 / 透明度；取消则原样恢复。

// 一张贴图的完整内容快照（take_for_edit 填，交给编辑器）。
struct Content {
  std::vector<uint8_t> pixels;  // BGRA，自顶向下，w*h*4
  int w = 0;
  int h = 0;
  POINT pos{};
  int zoom_percent = 100;
  int alpha = 100;
  bool topmost = true;
  bool show_border = true;
};

// 编辑请求回调：用户在某张贴图上点了「编辑…」。由 screenshot_host 注册并驱动编辑器。
using EditCallback = void (*)(void* ctx, int index);
void set_edit_callback(EditCallback cb, void* ctx);

// 取一张贴图的内容（复制像素）并隐藏它，准备进入编辑。失败返回 false。
bool take_for_edit(int index, Content& out, std::string& error);

// 编辑完成：用新像素替换指定贴图，恢复原位置 / 缩放 / 透明度并显示。
bool apply_edit(int index, std::vector<uint8_t>&& pixels, int w, int h);

// 取消编辑：原样重新显示（像素未动）。
void cancel_edit(int index);

// 用一张 BGRA 位图（自顶向下）创建贴图窗口，图片会被复制一份。
// screen_pos 是新窗口左上角的屏幕坐标；坐标会夹进虚屏，保证不会开到屏幕外。
bool show_pin(const void* bgra, int w, int h, int pitch, POINT screen_pos, const Options& opt,
              std::string& error);

// 接管一块已经按 w*4 行距排好的 BGRA 字节缓冲（w*h*4 字节），不再复制整图。
// 供覆盖层 / 剪贴板等本来就用字节 vector 的调用方使用；尺寸不匹配时拒绝并返回 false。
bool show_pin_owned(std::vector<uint8_t>&& pixels, int w, int h, POINT screen_pos,
                    const Options& opt, std::string& error);

// 接管长截图的 uint32 BGRA 输出（恰好 w*h 个像素），避免贴图时再复制整张长图。
bool show_pin_owned(std::vector<uint32_t>&& pixels, int w, int h, POINT screen_pos,
                    const Options& opt, std::string& error);

// 从剪贴板取图（CF_DIB / 注册的 PNG）贴一张。热键「贴图」用这条路。
// 剪贴板里是文字时返回 false（本工程不做「贴文字」，那不是截图工具的职责）。
bool show_pin_from_clipboard(POINT screen_pos, const Options& opt, std::string& error);

// 显隐全部（「显隐全部贴图」热键）。全部可见时隐藏，否则全部显示。
void toggle_all_visible();

// 关闭全部贴图窗口。
void close_all();

// 当前存活的贴图数量。
int count();

// 进程退出前的清理（销毁全部窗口、释放图片）。幂等。
void teardown();

}  // namespace gui::pin_window
