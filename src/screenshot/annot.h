// 标注绘制（3.23.0）：把 annot_math 的 Shape 画到 GDI+ 上，并支持「合成为输出位图」。
//
// 分工（刻意分开）：
//   · annot_math.h —— 纯几何与状态（可单测，不碰 GDI+）；
//   · 本模块       —— 只负责「怎么画」。命中测试、撤销、序号都在上层的纯逻辑里。
//
// 两个需要**原始桌面像素**的工具（马赛克、放大标注）从 RenderContext::desktop 直接取样，
// 而不是「先截图再画」：覆盖层的暗幕是画在同一张位图上的，如果从当前画布取样，
// 马赛克会把暗幕也像素化（选区外一圈灰块），放大标注会把暗幕一起放大。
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

#include "gui/annot_math.h"

namespace screenshot {

// 绘制上下文：一份只读的桌面位图 + 坐标系信息。
// desktop 是 capture::Snapshot 的 DIB 像素（32bpp BGRA、自顶向下、虚屏坐标）。
struct RenderContext {
  const uint8_t* desktop = nullptr;
  int desktop_pitch = 0;
  int vx = 0;
  int vy = 0;
  int vw = 0;
  int vh = 0;
  int dpi = 96;  // 用于把「像素线宽」换算成视觉一致的粗细
};

// 画一条标注（虚屏坐标）。gfx 是 Gdiplus::Graphics*。
// selected = true 时额外画一圈虚线选中框（拖动/缩放中的反馈）。
void draw_shape(void* gfx, const RenderContext& rc, const gui::annot_math::Shape& shape,
                bool selected);

// 把 region（虚屏坐标）内的「原图 + 全部标注」合成为 dst 指向的 32bpp BGRA 位图。
// dst_pitch 必须 >= region 宽度 × 4。返回 false 表示参数非法或位图建不出来。
bool render_region(const RenderContext& rc, const std::vector<gui::annot_math::Shape>& shapes,
                   const RECT& region, void* dst, int dst_pitch);

// 把标注直接画到**已有的** BGRA 缓冲上（原地，不再复制一张底图）（3.34.0）。
// 长图编辑用：整张长图最多 160MB，只为合成标注再复制一份不值得；而且长图的
// 「原图」就是这块缓冲本身，马赛克 / 放大标注的取样自然落在长图上。
// rc 必须指向同一块缓冲（desktop/pitch），vx/vy 是这块缓冲在「画布坐标」里的原点
// （整图 = 0,0；贴当前视口时是视口左上角）。
bool draw_shapes_on_bgra(void* dst, int w, int h, int pitch, const RenderContext& rc,
                         const std::vector<gui::annot_math::Shape>& shapes);

// 宽字符 → UTF-8（文字标注走工程统一的 gui::draw_text，它吃 UTF-8）。
std::string wide_to_utf8(const std::wstring& text);

}  // namespace screenshot
