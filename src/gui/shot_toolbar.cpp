// 截图工具条图标实现（3.35.0）。视觉语言与主窗口左栏图标一致：
// 描边 1.5、圆头圆角、实心只用在「尖端 / 色块」这类必须强调的地方。
//
// 每个图标都按格子的内切正方形定位（s = 半边长），窄屏按钮从 30 缩到 24 时整体等比缩小。
// 手画而不是走 icons 库的原因见 screenshot_overlay.cpp 的历史注释：那套 path 常量受限于
// 迷你 path 解析器（只支持 M/L/H/V/A/Z），17 个图标逐个手写路径既啰嗦又摆不准。
#include "gui/shot_toolbar.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

// gdiplus.h 依赖 PROPID / IStream（PropertyItem 的定义）—— 必须在它之前引入
// objbase.h + windows.h，否则 MSVC 下是「PROPID 未定义」（与 screenshot/annot.cpp 同一条）。
#include <objbase.h>
#include <windows.h>

#include <gdiplus.h>

#include <algorithm>
#include <cmath>
#include <string>

#include "gui/annot_math.h"
#include "gui/theme.h"
#include "gui/ui_ids.h"

namespace gui::shot_toolbar {
namespace {

namespace am = gui::annot_math;

Gdiplus::Color gp(const Color& c, BYTE alpha = 255) {
  return Gdiplus::Color(alpha, c.r, c.g, c.b);
}

}  // namespace

void draw_glyph(void* gfx_ptr, int slot, const RectF& r, const Color& color) {
  if (gfx_ptr == nullptr) return;
  Gdiplus::Graphics& gfx = *static_cast<Gdiplus::Graphics*>(gfx_ptr);
  Gdiplus::Pen pen(gp(color), 1.5f);
  pen.SetLineCap(Gdiplus::LineCapRound, Gdiplus::LineCapRound, Gdiplus::DashCapRound);
  pen.SetLineJoin(Gdiplus::LineJoinRound);
  Gdiplus::SolidBrush brush(gp(color));
  const float cx = r.x + r.w / 2;
  const float cy = r.y + r.h / 2;
  const float s = std::min(r.w, r.h) * 0.30f;

  // 撤销 / 重做共用：一段 3/4 圆弧 + 端点切向箭头。
  // 圆弧用 AddArc（角度制，0° 指向右、顺时针为正）；箭头按**切向**摆放，
  // 这样「从哪来 / 往哪去」一眼能看出来，而不是两个方向都像的小钩子。
  auto draw_arc_arrow = [&](bool redo) {
    const float rx = s;
    const float ry = s * 0.78f;
    const float start = redo ? 200.0f : 160.0f;
    const float sweep = redo ? 140.0f : -140.0f;
    Gdiplus::GraphicsPath path;
    path.AddArc(cx - rx, cy - ry, rx * 2, ry * 2, start, sweep);
    gfx.DrawPath(&pen, &path);

    const float rad = (start + sweep) * 3.14159265f / 180.0f;
    const float ex = cx + rx * std::cos(rad);
    const float ey = cy + ry * std::sin(rad);
    // 切向（对参数角求导再按 sweep 正负取方向）
    const float tx = -std::sin(rad) * (sweep > 0 ? 1.0f : -1.0f);
    const float ty = std::cos(rad) * (sweep > 0 ? 1.0f : -1.0f);
    const float len = std::max(std::sqrt(tx * tx + ty * ty), 0.001f);
    const float ux = tx / len;
    const float uy = ty / len;
    const float head = s * 0.55f;
    const float wing = s * 0.42f;
    Gdiplus::PointF tri[3] = {
        {ex + ux * head, ey + uy * head},
        {ex - uy * wing, ey + ux * wing},
        {ex + uy * wing, ey - ux * wing},
    };
    gfx.FillPolygon(&brush, tri, 3);
  };

  switch (slot) {
    case kOverlaySlotPointer: {
      // 指针：标准鼠标光标的剪影（尖角在左上，右侧一条斜边，尾部两笔）。
      // 第一版只有 5 个点、尾部没闭合，画出来像个「带缺口的三角形」，用户直接报「绘制有问题」。
      Gdiplus::PointF pts[7] = {
          {cx - s * 0.95f, cy - s * 0.95f},  // 尖角
          {cx - s * 0.95f, cy + s * 0.75f},  // 左边缘到底
          {cx - s * 0.35f, cy + s * 0.2f},   // 内凹
          {cx - s * 0.1f, cy + s * 0.95f},   // 尾部左
          {cx + s * 0.35f, cy + s * 0.72f},  // 尾部右
          {cx + s * 0.05f, cy + s * 0.05f},  // 回到斜边
          {cx + s * 0.5f, cy - s * 0.3f},    // 右边缘
      };
      gfx.FillPolygon(&brush, pts, 7);
      break;
    }
    case kOverlaySlotToolFirst + static_cast<int>(am::Tool::Rect):
      draw_rounded_stroke(&gfx, RectF(cx - s, cy - s, s * 2, s * 2), color, 2.0f);
      break;
    case kOverlaySlotToolFirst + static_cast<int>(am::Tool::Ellipse):
      gfx.DrawEllipse(&pen, Gdiplus::RectF(cx - s, cy - s, s * 2, s * 2));
      break;
    case kOverlaySlotToolFirst + static_cast<int>(am::Tool::Line):
      gfx.DrawLine(&pen, cx - s * 0.9f, cy + s * 0.9f, cx + s * 0.9f, cy - s * 0.9f);
      break;
    case kOverlaySlotToolFirst + static_cast<int>(am::Tool::Arrow): {
      // 箭杆留短一点，把空间让给箭头 —— 杆子满格时箭头只剩一小坨，看不出方向。
      const Gdiplus::PointF tail(cx - s * 0.9f, cy + s * 0.9f);
      const Gdiplus::PointF tip(cx + s * 0.85f, cy - s * 0.85f);
      gfx.DrawLine(&pen, tail.X, tail.Y, cx + s * 0.35f, cy - s * 0.35f);
      // 45° 方向的箭头：底边垂直于杆，等腰三角形。
      const float k = s * 0.62f;   // 箭头高度
      const float w = s * 0.42f;   // 半底宽
      Gdiplus::PointF tri[3] = {
          {tip.X, tip.Y},
          {tip.X - k * 0.7071f - w * 0.7071f, tip.Y + k * 0.7071f - w * 0.7071f},
          {tip.X - k * 0.7071f + w * 0.7071f, tip.Y + k * 0.7071f + w * 0.7071f},
      };
      gfx.FillPolygon(&brush, tri, 3);
      break;
    }
    case kOverlaySlotToolFirst + static_cast<int>(am::Tool::Pen): {
      // 画笔：一条 S 形曲线 + 左下笔尖。第一版这里是「四段折线」（=N 字形），认不出是笔。
      Gdiplus::GraphicsPath path;
      path.AddBezier(cx - s * 0.95f, cy + s * 0.55f, cx - s * 0.25f, cy + s * 0.75f,
                     cx + s * 0.2f, cy - s * 0.75f, cx + s * 0.95f, cy - s * 0.5f);
      gfx.DrawPath(&pen, &path);
      Gdiplus::PointF nib[3] = {{cx - s * 0.98f, cy + s * 0.95f},
                                {cx - s * 0.92f, cy + s * 0.45f},
                                {cx - s * 0.48f, cy + s * 0.92f}};
      gfx.FillPolygon(&brush, nib, 3);
      break;
    }
    case kOverlaySlotToolFirst + static_cast<int>(am::Tool::Marker): {
      // 荧光笔：一根 -35° 的粗圆头笔触（比折线更像「划重点」）。
      const Gdiplus::GraphicsState st = gfx.Save();
      gfx.TranslateTransform(cx, cy);
      gfx.RotateTransform(-35.0f);
      Gdiplus::Pen thick(gp(color), std::max(s * 0.85f, 3.0f));
      thick.SetLineCap(Gdiplus::LineCapRound, Gdiplus::LineCapRound, Gdiplus::DashCapRound);
      gfx.DrawLine(&thick, -s * 0.85f, 0.0f, s * 0.85f, 0.0f);
      gfx.Restore(st);
      break;
    }
    case kOverlaySlotToolFirst + static_cast<int>(am::Tool::Mosaic): {
      // 马赛克：3×3 交错色块（2 格只画得出「田」字，像色块而不像马赛克）。
      const float cell = s * 0.6f;
      const float gap = s * 0.08f;
      for (int iy = 0; iy < 3; ++iy) {
        for (int ix = 0; ix < 3; ++ix) {
          if (((ix + iy) & 1) != 0) continue;
          gfx.FillRectangle(&brush, cx - cell * 1.5f + ix * cell + gap,
                            cy - cell * 1.5f + iy * cell + gap, cell - gap * 2, cell - gap * 2);
        }
      }
      break;
    }
    case kOverlaySlotToolFirst + static_cast<int>(am::Tool::Text): {
      // 文字图标用「字形高度」而不是文本框高度对齐：字体 2 的 "T" 只占一个字高，
      // 第一版按 s*2.1 的高度垂直居中，实际渲染出来比旁边图标小一号（用户指出）。
      const char* kT = "T";
      const float h = s * 2.4f;  // 与其它图标的 2s 视觉高度对齐（字形本身留有行距）
      const float tw = measure_text(kT, 2);
      draw_text(&gfx, kT, cx - tw / 2, cy - h / 2, 2, color, true, h);
      break;
    }
    case kOverlaySlotToolFirst + static_cast<int>(am::Tool::Number):
      gfx.DrawEllipse(&pen, Gdiplus::RectF(cx - s * 0.95f, cy - s * 0.95f, s * 1.9f, s * 1.9f));
      draw_text(&gfx, "1", cx - measure_text("1", 5) / 2, cy - s * 0.62f, 5, color, true, s * 1.24f);
      break;
    case kOverlaySlotToolFirst + static_cast<int>(am::Tool::Spot):
      // 聚光灯：外圈 + 中心实心点（表示「只亮中间」）。
      gfx.DrawEllipse(&pen, Gdiplus::RectF(cx - s, cy - s, s * 2, s * 2));
      gfx.FillEllipse(&brush, Gdiplus::RectF(cx - s * 0.42f, cy - s * 0.42f, s * 0.84f, s * 0.84f));
      break;
    case kOverlaySlotToolFirst + static_cast<int>(am::Tool::Lens):
      // 放大标注：放大镜（圆 + 手柄 + 镜内一个小十字，与「取色放大镜」区分开）。
      gfx.DrawEllipse(&pen, Gdiplus::RectF(cx - s * 0.95f, cy - s * 0.95f, s * 1.6f, s * 1.6f));
      gfx.DrawLine(&pen, cx + s * 0.42f, cy + s * 0.42f, cx + s * 0.95f, cy + s * 0.95f);
      gfx.DrawLine(&pen, cx - s * 0.55f, cy - s * 0.15f, cx + s * 0.25f, cy - s * 0.15f);
      gfx.DrawLine(&pen, cx - s * 0.15f, cy - s * 0.55f, cx - s * 0.15f, cy + s * 0.25f);
      break;
    case kOverlaySlotUndo:
      draw_arc_arrow(false);
      break;
    case kOverlaySlotRedo:
      draw_arc_arrow(true);
      break;
    case kOverlaySlotCopy:
      // 复制：两张错位的圆角卡片（与主窗口「复制」按钮同一处理）。
      draw_rounded_stroke(&gfx, RectF(cx - s * 0.95f, cy - s * 0.35f, s * 1.25f, s * 1.25f), color,
                          1.5f);
      draw_rounded_stroke(&gfx, RectF(cx - s * 0.3f, cy - s * 0.95f, s * 1.25f, s * 1.25f), color,
                          1.5f);
      break;
    case kOverlaySlotSave:
      // 保存：软盘（外框 + 顶部滑盖实心 + 底部标签框）。
      draw_rounded_stroke(&gfx, RectF(cx - s, cy - s, s * 2, s * 2), color, 1.5f);
      gfx.FillRectangle(&brush, cx - s * 0.45f, cy - s, s * 0.9f, s * 0.5f);
      gfx.DrawRectangle(&pen, Gdiplus::RectF(cx - s * 0.55f, cy + s * 0.1f, s * 1.1f, s * 0.9f));
      break;
    case kOverlaySlotPin: {
      // 贴图：图钉（圆头 + 收颈 + 尖针）。
      // 走到这一版是第三稿：①「斜线 + 圆环」像杂符；②「横杠 + 竖杠」像字母 Ŧ（用户截图里
      // 就是它）—— 都要靠「头大、颈收、针尖」这个轮廓才认得出是图钉。
      gfx.FillEllipse(&brush, Gdiplus::RectF(cx - s * 0.62f, cy - s * 0.95f, s * 1.24f, s * 0.95f));
      gfx.DrawLine(&pen, cx - s * 0.28f, cy - s * 0.12f, cx - s * 0.16f, cy + s * 0.28f);
      gfx.DrawLine(&pen, cx + s * 0.28f, cy - s * 0.12f, cx + s * 0.16f, cy + s * 0.28f);
      gfx.DrawLine(&pen, cx - s * 0.16f, cy + s * 0.28f, cx, cy + s * 0.95f);
      gfx.DrawLine(&pen, cx + s * 0.16f, cy + s * 0.28f, cx, cy + s * 0.95f);
      break;
    }
    case kOverlaySlotClose:
      gfx.DrawLine(&pen, cx - s * 0.85f, cy - s * 0.85f, cx + s * 0.85f, cy + s * 0.85f);
      gfx.DrawLine(&pen, cx + s * 0.85f, cy - s * 0.85f, cx - s * 0.85f, cy + s * 0.85f);
      break;
    case kOverlaySlotClear:
      // 清空：垃圾桶（盖 + 桶身 + 两道竖线）——「撤销」只能一步步退，全部重来要靠它。
      gfx.DrawLine(&pen, cx - s * 0.75f, cy - s * 0.6f, cx + s * 0.75f, cy - s * 0.6f);
      gfx.DrawLine(&pen, cx - s * 0.3f, cy - s * 0.6f, cx - s * 0.3f, cy - s * 0.95f);
      gfx.DrawLine(&pen, cx + s * 0.3f, cy - s * 0.6f, cx + s * 0.3f, cy - s * 0.95f);
      gfx.DrawLine(&pen, cx - s * 0.6f, cy - s * 0.6f, cx - s * 0.45f, cy + s * 0.95f);
      gfx.DrawLine(&pen, cx + s * 0.6f, cy - s * 0.6f, cx + s * 0.45f, cy + s * 0.95f);
      gfx.DrawLine(&pen, cx - s * 0.45f, cy + s * 0.95f, cx + s * 0.45f, cy + s * 0.95f);
      gfx.DrawLine(&pen, cx - s * 0.05f, cy - s * 0.35f, cx - s * 0.05f, cy + s * 0.75f);
      gfx.DrawLine(&pen, cx + s * 0.25f, cy - s * 0.35f, cx + s * 0.25f, cy + s * 0.75f);
      break;
    default:
      break;
  }
}

}  // namespace gui::shot_toolbar
