// GDI+ 字体缓存（Canvas 与 widgets 共用）。
//
// 为什么单独抽出来：GDI+ 的 Font 对象是 GDI+ 资源，必须在 GdiplusShutdown 之前
// 显式释放；而且不能每次 draw_text / measure_text 都 new 一个。原先缓存藏在
// widgets.cpp 的匿名命名空间里，Canvas 作为新后端只能复制一份，复制后两份缓存
// 各自析构，退出时容易出现「一份已释放、另一份还在用」的悬空对象。
#pragma once

namespace Gdiplus {
class Font;
}

namespace gui::render {

// font 编号沿用 widgets.h 的历史契约（0..7）；越界回退正文。
Gdiplus::Font* cached_gdi_font(int font);

// 必须在 GdiplusShutdown 之前调用。
void reset_gdi_font_cache();

}  // namespace gui::render
