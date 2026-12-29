// 标注绘制实现。头文件说明分工，这里只记几个必须知道的做法。
#include "screenshot/annot.h"

// gdiplus.h 依赖 PROPID / IStream（PropertyItem 的定义）—— 必须在它之前引入
// objbase.h + windows.h，否则 MSVC 下是「PROPID 未定义」，MinGW 下同样报错。
#include <objbase.h>
#include <windows.h>

#include <gdiplus.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

#include "gui/widgets.h"

namespace screenshot {
namespace {

namespace am = gui::annot_math;

Gdiplus::Color color_of(uint32_t argb) {
  return Gdiplus::Color(static_cast<BYTE>((argb >> 24) & 0xFFu),
                        static_cast<BYTE>((argb >> 16) & 0xFFu),
                        static_cast<BYTE>((argb >> 8) & 0xFFu),
                        static_cast<BYTE>(argb & 0xFFu));
}

Gdiplus::Color with_alpha(uint32_t argb, BYTE alpha) {
  Gdiplus::Color c = color_of(argb);
  c = Gdiplus::Color(alpha, c.GetR(), c.GetG(), c.GetB());
  return c;
}

// 读桌面原图的一个像素（BGRA）。越界返回 0（画成黑），不抛错 ——
// 标注拖到屏幕边缘是常态，这里每次都做边界判断。
uint32_t sample_desktop(const RenderContext& rc, int x, int y) {
  if (rc.desktop == nullptr) return 0;
  if (x < rc.vx || y < rc.vy || x >= rc.vx + rc.vw || y >= rc.vy + rc.vh) return 0;
  const std::size_t off = static_cast<std::size_t>(y - rc.vy) *
                              static_cast<std::size_t>(rc.desktop_pitch) +
                          static_cast<std::size_t>(x - rc.vx) * 4u;
  uint32_t bgra = 0;
  std::memcpy(&bgra, rc.desktop + off, sizeof(bgra));
  return bgra;
}

RECT rect_of(const am::RectI& r) { return RECT{r.x, r.y, r.right(), r.bottom()}; }

void draw_polyline(Gdiplus::Graphics* g, const std::vector<am::PointI>& pts, const Gdiplus::Pen& pen) {
  if (pts.size() < 2) return;
  std::vector<Gdiplus::Point> gp;
  gp.reserve(pts.size());
  for (const am::PointI& p : pts) gp.emplace_back(p.x, p.y);
  // 用 DrawLines 而不是逐段 DrawLine：折线拐角处的连接方式由 Pen 的 LineJoin 决定，
  // 逐段画会在每个拐点留下缺口（低透明度画笔尤其明显）。
  g->DrawLines(&pen, gp.data(), static_cast<INT>(gp.size()));
}

void draw_arrow(Gdiplus::Graphics* g, const am::Shape& s) {
  if (s.pts.size() < 2) return;
  const am::PointI& a = s.pts.front();
  const am::PointI& b = s.pts.back();
  Gdiplus::Pen pen(color_of(s.argb), static_cast<Gdiplus::REAL>(s.thickness));
  pen.SetLineCap(Gdiplus::LineCapRound, Gdiplus::LineCapRound, Gdiplus::DashCapRound);
  g->DrawLine(&pen, a.x, a.y, b.x, b.y);

  const double dx = b.x - a.x;
  const double dy = b.y - a.y;
  const double len = std::sqrt(dx * dx + dy * dy);
  if (len < 1.0) return;
  const double ang = std::atan2(dy, dx);
  // 箭头长度：整体放大一档，长箭头的头也要够醒目（用户反馈原来太小）。
  // 下限 18 保证细线也有明显箭头；随线宽增长（×4.5）；短箭头按总长的一半收，避免头比箭身还长。
  const double head = std::min(std::max(18.0, s.thickness * 4.5), len * 0.55);
  const double spread = 0.46;  // 约 26°，比更瘦的箭头填充面积大、更显眼
  const Gdiplus::PointF tip(static_cast<Gdiplus::REAL>(b.x), static_cast<Gdiplus::REAL>(b.y));
  const Gdiplus::PointF left(
      static_cast<Gdiplus::REAL>(b.x - head * std::cos(ang - spread)),
      static_cast<Gdiplus::REAL>(b.y - head * std::sin(ang - spread)));
  const Gdiplus::PointF right(
      static_cast<Gdiplus::REAL>(b.x - head * std::cos(ang + spread)),
      static_cast<Gdiplus::REAL>(b.y - head * std::sin(ang + spread)));
  Gdiplus::PointF tri[3] = {tip, left, right};
  Gdiplus::SolidBrush brush(color_of(s.argb));
  g->FillPolygon(&brush, tri, 3);
}

// 马赛克：按块取原图中点像素填满整块。取中点而不是平均值 —— 前者在放大观察时更接近
// 「原图被模糊」，后者会让整块变灰，打码区域与周围明显脱节。
//
// 性能：不能逐块 Gdiplus::SolidBrush + FillRectangle —— 1080p 选区约 6 万块，而拖动草稿
// 每帧都要重画一次（鼠标每动一下就 invalidate），几十万次 GDI+ 调用让马赛克拉框明显不
// 跟手（其它工具只是一笔描边，所以没这个感觉）。改成先把每块的采样色写进一张
// cols×rows 的小位图（1 像素 = 1 块），再一次性最近邻放大到矩形 —— 整块只做 1 次 DrawImage。
void draw_mosaic(Gdiplus::Graphics* g, const RenderContext& rc, const am::Shape& s) {
  const int block = am::mosaic_block(s.thickness);
  const RECT r = rect_of(s.rect);
  if (r.right <= r.left || r.bottom <= r.top) return;
  const int w = static_cast<int>(r.right - r.left);
  const int h = static_cast<int>(r.bottom - r.top);
  const int cols = (w + block - 1) / block;
  const int rows = (h + block - 1) / block;
  if (cols <= 0 || rows <= 0) return;

  // PixelFormat32bppARGB 的显存布局就是小端 0xAARRGGBB，可直接按 uint32_t 填。
  std::vector<uint32_t> cells(static_cast<std::size_t>(cols) * static_cast<std::size_t>(rows));
  for (int j = 0; j < rows; ++j) {
    const int y = r.top + j * block;
    const int bh = std::min(block, static_cast<int>(r.bottom) - y);
    for (int i = 0; i < cols; ++i) {
      const int x = r.left + i * block;
      const int bw = std::min(block, static_cast<int>(r.right) - x);
      const uint32_t px = sample_desktop(rc, x + bw / 2, y + bh / 2);
      const std::size_t index =
          static_cast<std::size_t>(j) * static_cast<std::size_t>(cols) + static_cast<std::size_t>(i);
      cells[index] = 0xFF000000u | (px & 0x00FFFFFFu);
    }
  }
  Gdiplus::Bitmap tile_bmp(cols, rows, cols * 4, PixelFormat32bppARGB,
                           reinterpret_cast<BYTE*>(cells.data()));
  if (tile_bmp.GetLastStatus() != Gdiplus::Ok) return;

  // 放大后的边长取 cols*block（比 w 大出最后一块的零头），用交集裁剪把溢出部分切掉 ——
  // 这样每块的边界仍落在 i*block 上，与逐块 FillRectangle 的格子完全一致（直接缩到 w
  // 会让各块宽度不均，边缘那列颜色会抖）。
  const Gdiplus::GraphicsState state = g->Save();
  g->SetClip(Gdiplus::Rect(r.left, r.top, w, h), Gdiplus::CombineModeIntersect);
  g->SetInterpolationMode(Gdiplus::InterpolationModeNearestNeighbor);
  g->SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
  g->DrawImage(&tile_bmp, Gdiplus::Rect(r.left, r.top, cols * block, rows * block), 0, 0, cols,
               rows, Gdiplus::UnitPixel);
  g->Restore(state);
}

// 放大标注：把矩形中心 1/zoom 大小的原图铺满矩形。
void draw_lens(Gdiplus::Graphics* g, const RenderContext& rc, const am::Shape& s) {
  const RECT r = rect_of(s.rect);
  if (r.right <= r.left || r.bottom <= r.top) return;
  const int w = r.right - r.left;
  const int h = r.bottom - r.top;
  const double zoom = 2.0;
  const int src_w = std::max(1, static_cast<int>(w / zoom));
  const int src_h = std::max(1, static_cast<int>(h / zoom));
  const int src_x = r.left + (w - src_w) / 2;
  const int src_y = r.top + (h - src_h) / 2;

  const Gdiplus::GraphicsState state = g->Save();
  g->SetClip(Gdiplus::Rect(r.left, r.top, w, h));
  if (rc.desktop != nullptr) {
    Gdiplus::Bitmap desk(rc.vw, rc.vh, rc.desktop_pitch, PixelFormat32bppRGB,
                         const_cast<BYTE*>(rc.desktop));
    if (desk.GetLastStatus() == Gdiplus::Ok) {
      g->SetInterpolationMode(Gdiplus::InterpolationModeNearestNeighbor);
      g->SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
      g->DrawImage(&desk, Gdiplus::Rect(r.left, r.top, w, h), src_x - rc.vx, src_y - rc.vy,
                   src_w, src_h, Gdiplus::UnitPixel);
    }
  }
  g->Restore(state);
  Gdiplus::Pen pen(color_of(s.argb), static_cast<Gdiplus::REAL>(std::max(1, s.thickness)));
  g->DrawRectangle(&pen, Gdiplus::Rect(r.left, r.top, w - 1, h - 1));
}

// 聚光灯：矩形内、椭圆外压暗。用「矩形 + 椭圆两个 figure 的 alternate 填充」一次画出
// 环形区域 —— 比「先铺黑再抠椭圆」简单得多，而且不需要第二次取样原图。
void draw_spot(Gdiplus::Graphics* g, const am::Shape& s) {
  const RECT r = rect_of(s.rect);
  if (r.right <= r.left || r.bottom <= r.top) return;
  Gdiplus::GraphicsPath path;
  const int w = static_cast<int>(r.right - r.left);
  const int h = static_cast<int>(r.bottom - r.top);
  path.AddRectangle(Gdiplus::Rect(r.left, r.top, w, h));
  path.AddEllipse(Gdiplus::Rect(r.left, r.top, w, h));
  Gdiplus::SolidBrush brush(Gdiplus::Color(112, 0, 0, 0));
  g->FillPath(&brush, &path);
  Gdiplus::Pen pen(color_of(s.argb), 1.0f);
  g->DrawEllipse(&pen, Gdiplus::Rect(r.left, r.top, w - 1, h - 1));
}

void draw_number(Gdiplus::Graphics* g, const am::Shape& s) {
  const RECT r = rect_of(s.rect);
  const int w = std::max(1, static_cast<int>(r.right - r.left));
  const int h = std::max(1, static_cast<int>(r.bottom - r.top));
  Gdiplus::SolidBrush brush(color_of(s.argb));
  g->FillEllipse(&brush, Gdiplus::Rect(r.left, r.top, w - 1, h - 1));

  const std::string text = std::to_string(s.number);
  const float tw = gui::measure_text(text, 2);
  gui::draw_text(g, text, static_cast<float>(r.left) + (static_cast<float>(w) - tw) / 2.0f,
                 static_cast<float>(r.top), 2, gui::Color(255, 255, 255),
                 true, static_cast<float>(h));
}

void draw_text_shape(void* gfx, const am::Shape& s) {
  if (s.text.empty()) return;
  const std::string utf8 = wide_to_utf8(s.text);
  // 文字标注用工程统一的字体缓存（与设置页同一套字体），字号固定 2（16px）：
  // 截图里的文字需要「一眼可读」，跟着线宽缩放会让细线上的文字糊成一团。
  gui::draw_text(gfx, utf8, static_cast<float>(s.rect.x), static_cast<float>(s.rect.y), 2,
                 gui::Color(static_cast<uint8_t>((s.argb >> 16) & 0xFF),
                            static_cast<uint8_t>((s.argb >> 8) & 0xFF),
                            static_cast<uint8_t>(s.argb & 0xFF)),
                 false, 0.0f);
}

}  // namespace

std::string wide_to_utf8(const std::wstring& text) {
  if (text.empty()) return std::string();
  const int need = ::WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                         nullptr, 0, nullptr, nullptr);
  if (need <= 0) return std::string();
  std::string out(static_cast<std::size_t>(need), '\0');
  ::WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), need,
                        nullptr, nullptr);
  return out;
}

void draw_shape(void* gfx, const RenderContext& rc, const am::Shape& s, bool selected) {
  auto* g = static_cast<Gdiplus::Graphics*>(gfx);
  if (g == nullptr) return;

  const RECT r = rect_of(s.rect);
  const Gdiplus::REAL thickness = static_cast<Gdiplus::REAL>(std::max(1, s.thickness));
  const int rw = std::max(1, static_cast<int>(r.right - r.left) - 1);
  const int rh = std::max(1, static_cast<int>(r.bottom - r.top) - 1);

  switch (s.tool) {
    case am::Tool::Rect: {
      Gdiplus::Pen pen(color_of(s.argb), thickness);
      g->DrawRectangle(&pen, Gdiplus::Rect(r.left, r.top, rw, rh));
      break;
    }
    case am::Tool::Ellipse: {
      Gdiplus::Pen pen(color_of(s.argb), thickness);
      g->DrawEllipse(&pen, Gdiplus::Rect(r.left, r.top, rw, rh));
      break;
    }
    case am::Tool::Line: {
      if (s.pts.size() >= 2) {
        Gdiplus::Pen pen(color_of(s.argb), thickness);
        pen.SetLineCap(Gdiplus::LineCapRound, Gdiplus::LineCapRound, Gdiplus::DashCapRound);
        g->DrawLine(&pen, s.pts.front().x, s.pts.front().y, s.pts.back().x, s.pts.back().y);
      }
      break;
    }
    case am::Tool::Arrow:
      draw_arrow(g, s);
      break;
    case am::Tool::Pen: {
      Gdiplus::Pen pen(color_of(s.argb), thickness);
      pen.SetLineJoin(Gdiplus::LineJoinRound);
      pen.SetLineCap(Gdiplus::LineCapRound, Gdiplus::LineCapRound, Gdiplus::DashCapRound);
      draw_polyline(g, s.pts, pen);
      break;
    }
    case am::Tool::Marker: {
      // 荧光笔：加粗 + 半透明，压在原图上仍能看清底下的字。
      Gdiplus::Pen pen(with_alpha(s.argb, 110), thickness * 3.0f);
      pen.SetLineJoin(Gdiplus::LineJoinRound);
      pen.SetLineCap(Gdiplus::LineCapRound, Gdiplus::LineCapRound, Gdiplus::DashCapRound);
      draw_polyline(g, s.pts, pen);
      break;
    }
    case am::Tool::Mosaic:
      draw_mosaic(g, rc, s);
      break;
    case am::Tool::Text:
      draw_text_shape(gfx, s);
      break;
    case am::Tool::Number:
      draw_number(g, s);
      break;
    case am::Tool::Spot:
      draw_spot(g, s);
      break;
    case am::Tool::Lens:
      draw_lens(g, rc, s);
      break;
    default:
      break;
  }

  if (selected) {
    const am::RectI b = am::shape_bounds(s);
    Gdiplus::Pen pen(Gdiplus::Color(255, 0, 120, 212), 1.0f);
    pen.SetDashStyle(Gdiplus::DashStyleDash);
    const RECT br = rect_of(b);
    g->DrawRectangle(&pen, Gdiplus::Rect(br.left - 2, br.top - 2,
                                         static_cast<int>(br.right - br.left) + 4,
                                         static_cast<int>(br.bottom - br.top) + 4));
  }
}

bool render_region(const RenderContext& rc, const std::vector<am::Shape>& shapes, const RECT& region,
                   void* dst, int dst_pitch) {
  if (dst == nullptr) return false;
  const int w = static_cast<int>(region.right) - region.left;
  const int h = static_cast<int>(region.bottom) - region.top;
  if (w <= 0 || h <= 0 || dst_pitch < w * 4) return false;

  Gdiplus::Bitmap out(w, h, dst_pitch, PixelFormat32bppRGB, static_cast<BYTE*>(dst));
  if (out.GetLastStatus() != Gdiplus::Ok) return false;
  Gdiplus::Graphics g(&out);
  g.SetCompositingMode(Gdiplus::CompositingModeSourceOver);

  // 底板：选区内的原图。用 DrawImage 的九参数重载直接指定位图内的源矩形，
  // 不需要再拷贝一份中间位图（4K 选区就是 8MB）。
  if (rc.desktop != nullptr && rc.vw > 0 && rc.vh > 0) {
    Gdiplus::Bitmap desk(rc.vw, rc.vh, rc.desktop_pitch, PixelFormat32bppRGB,
                         const_cast<BYTE*>(rc.desktop));
    if (desk.GetLastStatus() == Gdiplus::Ok) {
      g.DrawImage(&desk, Gdiplus::Rect(0, 0, w, h), region.left - rc.vx, region.top - rc.vy, w, h,
                  Gdiplus::UnitPixel);
    }
  }

  // 标注用虚屏坐标绘制，所以整体平移一次，之后与覆盖层同一套坐标。
  g.TranslateTransform(static_cast<Gdiplus::REAL>(-region.left),
                       static_cast<Gdiplus::REAL>(-region.top));
  for (const am::Shape& s : shapes) draw_shape(&g, rc, s, false);
  g.ResetTransform();
  return true;
}

bool draw_shapes_on_bgra(void* dst, int w, int h, int pitch, const RenderContext& rc,
                         const std::vector<am::Shape>& shapes) {
  if (dst == nullptr || w <= 0 || h <= 0 || pitch < w * 4) return false;
  // 直接包装既有内存：GDI+ 的绘制会写回这块缓冲，不需要额外的副本。
  Gdiplus::Bitmap out(w, h, pitch, PixelFormat32bppRGB, static_cast<BYTE*>(dst));
  if (out.GetLastStatus() != Gdiplus::Ok) return false;
  Gdiplus::Graphics g(&out);
  g.SetCompositingMode(Gdiplus::CompositingModeSourceOver);
  g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
  // rc.vx/vy 决定马赛克与放大标注从哪取样：整图时 0，贴视口时是视口左上角的画布坐标。
  for (const am::Shape& s : shapes) draw_shape(&g, rc, s, false);
  g.Flush();
  return true;
}

}  // namespace screenshot
