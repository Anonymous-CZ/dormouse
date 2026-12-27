// Canvas 版基础控件：卡片 / 按钮 / 徽章 / InfoBar / 分段 / 滑块 / 开关。
//
// 这些函数是阶段 2 逐页迁移用的**后端无关**版本。当前 GDI+ 页面仍可直接调用
// widgets.cpp 的同名函数；迁移中的页面改为接收 FrameContext::canvas()，两边使用
// 同一套 Palette、尺寸常量和数值换算，避免 D2D 页面与 GDI 页面长得不一样。
#pragma once

#include "gui/render/canvas.h"
#include "gui/widgets.h"

namespace gui::render {

void draw_card(Canvas& canvas, const RectF& rect, float radius = 8.0f, bool hover = false);
void draw_button(Canvas& canvas, const Button& btn, BtnState state);
void draw_chip(Canvas& canvas, const RectF& rect, const Chip& chip);
void draw_info_bar(Canvas& canvas, const InfoBar& bar);
void draw_segmented(Canvas& canvas, const Segmented& seg);
void draw_slider(Canvas& canvas, const Slider& slider, BtnState state);
void draw_switch(Canvas& canvas, const Switch& sw, BtnState state);

}  // namespace gui::render
