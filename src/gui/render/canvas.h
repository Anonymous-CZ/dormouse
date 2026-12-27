// 渲染画布抽象（阶段 1 的 D2D 迁移地基）。
//
// 当前主窗口仍完整使用 GDI+；这里先定义**最小的后端契约**，并提供两份实现：
//   · GdiCanvas：包装现有 GDI+ Graphics，行为与当前页面绘制一致；
//   · D2dCanvas：Direct2D + DirectWrite，最小可用（清屏 / 矩形 / 圆角矩形 / 单行文本）。
//
// 这一层不是「让现有 384 处 draw_text 立刻改用 D2D」——那会把一次结构性改动变成
// 全页面重写。先把文字规格、测量和绘制收口到可替换的 Canvas，后续阶段 2 才能按页面
// 逐步切换，并在同一套像素对照下验证。
//
// 坐标约定：Canvas 的坐标全是 96-DPI 逻辑单位；GdiCanvas 沿用调用方已经设置好的
// GDI+ 世界变换，D2dCanvas 在构造时按 scale 设置自己的变换。measure_text 返回逻辑宽度，
// 不乘 scale（与 GDI+ MeasureString 的世界变换行为一致）。
#pragma once

#include <memory>
#include <string>

#include "gui/render/font_spec.h"
#include "gui/theme.h"

namespace gui::render {

struct CanvasRect {
  float x = 0, y = 0, w = 0, h = 0;
  CanvasRect() = default;
  CanvasRect(float xx, float yy, float ww, float hh) : x(xx), y(yy), w(ww), h(hh) {}
};

struct TextMetrics {
  float width = 0;
  float height = 0;
};

// 文本引擎契约：测量与单行绘制。单独抽出来是为了让阶段 2 可以先替换文字后端
// （例如 DirectWrite 测量 + GDI 绘制）而不必同时改矩形/图标等其他绘制能力。
class TextEngine {
 public:
  virtual ~TextEngine() = default;

  // 单行文本，坐标是文本左上角（与 GDI+ DrawString 的 PointF 语义一致）。
  virtual void draw_text(const std::string& utf8, float x, float y, FontRole font,
                         const Color& color, bool vcenter_in = false, float line_h = 0) = 0;
  virtual TextMetrics measure_text(const std::string& utf8, FontRole font) = 0;
};

class Canvas : public TextEngine {
 public:
  ~Canvas() override = default;

  virtual bool valid() const = 0;
  virtual void clear(const Color& color) = 0;
  virtual void fill_rect(const CanvasRect& rect, const Color& color) = 0;
  virtual void fill_rounded_rect(const CanvasRect& rect, const Color& color, float radius) = 0;
  virtual void stroke_rounded_rect(const CanvasRect& rect, const Color& color, float radius,
                                   float width = 1.0f) = 0;
  virtual void draw_line(float x1, float y1, float x2, float y2, const Color& color,
                         float width = 1.0f) = 0;

  // 内容滚动裁剪。GDI+ 后端由调用方的 Graphics 裁剪负责，Direct2D 后端需要
  // 显式压入同一块裁剪区，否则页面会穿过自绘标题栏。
  virtual void push_clip(const CanvasRect& rect) = 0;
  virtual void pop_clip() = 0;

  // Lucide 24×24 路径图标，center + size（正方形）。stroke 是 24×24 viewBox 下的
  // 描边宽度（默认 2，Lucide 标准）；调用方传 icons::XXX 的 path 数据。
  virtual void draw_icon(const char* path_d, float cx, float cy, float size, const Color& color,
                         float stroke = 2.0f) = 0;
};

// GDI+ 后端。gdiplus_graphics 由调用方持有，生命周期必须覆盖 Canvas。
std::unique_ptr<Canvas> make_gdi_canvas(void* gdiplus_graphics);

// Direct2D 后端。hdc 必须是已经选好目标位图的 DC；width/height 是目标像素尺寸。
// 创建失败时返回一个 valid()==false 的对象，调用方可据此回退 GDI+，绝不崩溃。
std::unique_ptr<Canvas> make_d2d_canvas(void* hdc, int width, int height, float scale = 1.0f);

// 窗口隐藏或最小化后释放 Direct2D 的设备相关缓存。工厂和字体格式会在下一帧按需重建，
// 这样托盘驻留时不会继续保留与最后一张画面相关的设备资源。
void discard_d2d_resources();

}  // namespace gui::render
