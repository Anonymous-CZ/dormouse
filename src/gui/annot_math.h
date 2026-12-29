// 标注编辑的纯逻辑（3.23.0）：工具表、标注模型、撤销 / 重做、命中测试、序号自增。
//
// 与 hotkey_math.h / screenshot_math.h 同一约定：**刻意不 include <windows.h> / gdiplus**。
// 原因很实际：这层语义一旦写进 GDI+ 绘制函数（"画的时候顺手判一下"），就再也无法单测，
// 而「标注点了没选中」「撤销回退两步」「序号永远是 1」这类缺陷在截图工具里出现频率极高，
// 且只能靠人眼在覆盖层上发现。几何底座复用 screenshot_math.h（PointI / RectI）。
//
// 模型约定（改之前先读）：
//   · 一个 Shape 就是一条标注。两点工具（直线 / 箭头）用 pts[0]、pts[1]；
//     自由轨迹工具（画笔 / 荧光笔）用整个 pts；其余工具用 rect 定位。
//   · rect 对轨迹类工具是**缓存的包围盒**（绘制与命中都读 pts 算出来的，不读 rect）；
//     对矩形 / 椭圆 / 文字 / 马赛克 / 聚光灯 / 放大 / 序号，rect 才是真值。
//   · 撤销是**整份快照**而不是「反向操作」。标注数量在几十条量级，快照的代价极低，
//     换来的是「拖动 / 缩放 / 文字改写 / 删除」全部走一条路径 —— 反向操作要为每种
//     操作各写一个逆操作，其中「拖动后又缩放」的逆序一旦写错就是静默的数据损坏。
#pragma once

#include <string>
#include <utility>
#include <vector>

#include "gui/screenshot_math.h"

namespace gui::annot_math {

using screenshot_math::PointI;
using screenshot_math::RectI;

// ───────────────────────── 工具 ─────────────────────────

enum class Tool {
  Rect = 0,
  Ellipse = 1,
  Line = 2,
  Arrow = 3,
  Pen = 4,
  Marker = 5,
  Mosaic = 6,
  Text = 7,
  Number = 8,
  Spot = 9,
  Lens = 10,
};

inline constexpr int kToolCount = 11;

// 界面文案（工具栏提示与标注列表共用）。
inline const char* tool_label(Tool t) {
  switch (t) {
    case Tool::Rect:
      return "矩形";
    case Tool::Ellipse:
      return "椭圆";
    case Tool::Line:
      return "直线";
    case Tool::Arrow:
      return "箭头";
    case Tool::Pen:
      return "画笔";
    case Tool::Marker:
      return "荧光笔";
    case Tool::Mosaic:
      return "马赛克";
    case Tool::Text:
      return "文字";
    case Tool::Number:
      return "序号";
    case Tool::Spot:
      return "聚光灯";
    case Tool::Lens:
      return "放大";
    default:
      return "?";
  }
}

// 配置串（落盘「上次用的工具」）。与 tool_from_key 互逆。
inline std::string tool_key(Tool t) {
  switch (t) {
    case Tool::Rect:
      return "rect";
    case Tool::Ellipse:
      return "ellipse";
    case Tool::Line:
      return "line";
    case Tool::Arrow:
      return "arrow";
    case Tool::Pen:
      return "pen";
    case Tool::Marker:
      return "marker";
    case Tool::Mosaic:
      return "mosaic";
    case Tool::Text:
      return "text";
    case Tool::Number:
      return "number";
    case Tool::Spot:
      return "spot";
    case Tool::Lens:
      return "lens";
    default:
      return "rect";
  }
}

inline Tool tool_from_key(const std::string& key) {
  for (int i = 0; i < kToolCount; ++i) {
    const Tool t = static_cast<Tool>(i);
    if (tool_key(t) == key) return t;
  }
  return Tool::Rect;
}

// 自由轨迹工具：按下后跟随鼠标累积点，松手成一条标注。
inline bool is_drag_tool(Tool t) { return t == Tool::Pen || t == Tool::Marker; }

// 两点工具：按下定起点、松手定终点（直线 / 箭头）。
inline bool is_two_point_tool(Tool t) { return t == Tool::Line || t == Tool::Arrow; }

// 轨迹类工具（命中和包围盒都按 pts 算，而不是 rect）。
inline bool is_track_tool(Tool t) { return is_drag_tool(t) || is_two_point_tool(t); }

// 填充类工具（聚光灯画的是填充圆，其余是描边）。
inline bool is_filled_tool(Tool t) { return t == Tool::Spot; }

// 文字类工具需要弹输入框（覆盖层里唯一的文本输入入口）。
inline bool is_text_tool(Tool t) { return t == Tool::Text; }

// 拖动中的草稿要不要借用「选中框」那圈虚线（draw_shape 的 selected 参数）。
// 只有马赛克需要：它拖动时只铺马赛克块、没有任何自己的描边，不画这圈框就看不出当前
// 框到的范围（其它工具都自带描边或图形）。松手后 doc().add() 会自动选中它，同一圈
// 虚线才出现 —— 否则用户看到的就是「停手才看到马赛克范围」。
inline bool draft_needs_outline(Tool t) { return t == Tool::Mosaic; }

// ───────────────────────── 标注 ─────────────────────────

struct Shape {
  Tool tool = Tool::Rect;
  RectI rect;                  // 包围盒（轨迹类工具由 pts 现算，这里只是缓存）
  std::vector<PointI> pts;     // 轨迹 / 两点端点
  int thickness = 3;           // 线宽（像素），马赛克用它换算块尺寸
  uint32_t argb = 0xFFFF3B30;  // 颜色（ARGB，A 恒 FF —— 标注不透明确保截图可读）
  std::wstring text;           // Text 的内容
  int number = 0;              // Number 的序号
};

// 标注的包围盒。轨迹类按点集算（包含 thickness 的一半，抓取才抓得住描边）。
inline RectI shape_bounds(const Shape& s) {
  if (is_track_tool(s.tool) && !s.pts.empty()) {
    int x1 = s.pts[0].x;
    int y1 = s.pts[0].y;
    int x2 = x1;
    int y2 = y1;
    for (const PointI& p : s.pts) {
      x1 = (p.x < x1) ? p.x : x1;
      y1 = (p.y < y1) ? p.y : y1;
      x2 = (p.x > x2) ? p.x : x2;
      y2 = (p.y > y2) ? p.y : y2;
    }
    return RectI{x1, y1, x2 - x1, y2 - y1};
  }
  return s.rect;
}

// 点到线段的最短距离（画笔轨迹命中的核心）。退化线段（两端重合）退化成点距。
//
// 分三段（投影参数 t 与 [0, len2] 比较），而不是「先夹 t 再算距离」：
// 夹 t 之后再套叉积公式在 len2 那一端会得到 0（叉积恒等于 t 的边界值），
// 表现为「线段外侧的点全部判成命中」，也就是整块包围盒都点不动。
inline int point_seg_distance(const PointI& p, const PointI& a, const PointI& b) {
  const long long dx = static_cast<long long>(b.x) - a.x;
  const long long dy = static_cast<long long>(b.y) - a.y;
  const long long apx = static_cast<long long>(p.x) - a.x;
  const long long apy = static_cast<long long>(p.y) - a.y;
  const long long len2 = dx * dx + dy * dy;

  long long num = 0;  // 距离² 的分子
  long long den = 1;  // 距离² 的分母
  if (len2 == 0) {
    num = apx * apx + apy * apy;
    den = 1;
  } else {
    const long long t = apx * dx + apy * dy;  // 投影长度 × len2
    if (t <= 0) {
      num = apx * apx + apy * apy;
      den = 1;
    } else if (t >= len2) {
      const long long bpx = static_cast<long long>(p.x) - b.x;
      const long long bpy = static_cast<long long>(p.y) - b.y;
      num = bpx * bpx + bpy * bpy;
      den = 1;
    } else {
      // 垂足在线段内：|cross| / |d|，两边平方避免开方前的精度损失。
      const long long cross = dx * apy - dy * apx;
      num = cross * cross;
      den = len2;
    }
  }
  const long long d2 = num / den;
  long long r = 0;
  while ((r + 1) * (r + 1) <= d2) ++r;
  return static_cast<int>(r);
}

// 点是否命中一条标注。tol 是额外容差（像素），由覆盖层按 DPI 传 2~4。
// 描边类标注的判定宽度是 thickness/2 + tol：只判包围盒会让「空心矩形内部」变成
// 一块点不动的死区 —— 用户想点中旁边的标注却被它的内框吃掉。
inline bool hit_shape_one(const Shape& s, const PointI& p, int tol) {
  const int grab = s.thickness / 2 + tol;
  if (is_track_tool(s.tool) && !s.pts.empty()) {
    if (s.pts.size() == 1) {
      const int dx = p.x - s.pts[0].x;
      const int dy = p.y - s.pts[0].y;
      return dx * dx + dy * dy <= grab * grab;
    }
    // 先按包围盒（含容差）粗筛：绝大多数点在第一层就被否掉，逐段求距只发生在附近。
    const RectI box = screenshot_math::inflate(shape_bounds(s), grab);
    if (!box.contains(p)) return false;
    for (std::size_t i = 1; i < s.pts.size(); ++i) {
      if (point_seg_distance(p, s.pts[i - 1], s.pts[i]) <= grab) return true;
    }
    return false;
  }
  if (is_filled_tool(s.tool)) {
    return screenshot_math::inflate(s.rect, grab).contains(p);
  }
  // 描边类（矩形 / 椭圆 / 文字 / 马赛克 / 放大 / 序号）：容差内即命中。
  // 刻意**不**区分「边框 vs 内部」：这些工具的框内通常就是用户想抓的标注本体，
  // 而且区分需要逐工具写几何判定（椭圆还得解方程），收益远小于复杂度。
  return screenshot_math::inflate(s.rect, grab).contains(p);
}

// 顶层优先（后画的压在上面）。未命中返回 -1。
inline int hit_shape(const std::vector<Shape>& shapes, const PointI& p, int tol) {
  for (int i = static_cast<int>(shapes.size()) - 1; i >= 0; --i) {
    if (hit_shape_one(shapes[static_cast<std::size_t>(i)], p, tol)) return i;
  }
  return -1;
}

// 下一个可用序号：最大已用号 + 1（最小 1）。重复号只能来自撤销后重画，不影响结果。
inline int next_number(const std::vector<Shape>& shapes) {
  int max_n = 0;
  for (const Shape& s : shapes) {
    if (s.tool == Tool::Number && s.number > max_n) max_n = s.number;
  }
  return max_n + 1;
}

// 马赛克块尺寸：随线宽线性增长，夹在 [2, 32]。
// 下限 2 是因为 1px 块等于没打码（只是重画一遍原图）；上限 32 避免大选区被糊成纯色块，
// 用户看不出打码的是什么反而更不安全。
inline int mosaic_block(int thickness) {
  int v = thickness * 2;
  if (v < 2) v = 2;
  if (v > 32) v = 32;
  return v;
}

// 把标注夹进选区（不允许标注跑到选区外：截图裁剪后那部分会直接消失）。
inline RectI clamp_to_selection(const RectI& r, const RectI& selection) {
  return screenshot_math::clamp_to(r, selection);
}

// 整体平移（拖动标注）。轨迹类工具连点一起平移。
inline void translate_shape(Shape& s, int dx, int dy) {
  s.rect.x += dx;
  s.rect.y += dy;
  for (PointI& p : s.pts) {
    p.x += dx;
    p.y += dy;
  }
}

// 批量平移（裁切时把标注坐标系从「旧画布」搬到「新画布」）。
inline void translate_shapes(std::vector<Shape>& shapes, int dx, int dy) {
  if (dx == 0 && dy == 0) return;
  for (Shape& s : shapes) translate_shape(s, dx, dy);
}

// 丢弃「完全落在 keep 之外」的标注（裁切后界外标注会直接消失，留着只会在绘制时被裁掉）。
// 部分相交的保留 —— 它们会被缓冲边界自然裁掉，比按几何精确裁剪（椭圆/曲线交并）稳妥得多。
inline void drop_shapes_outside(std::vector<Shape>& shapes, const RectI& keep) {
  std::vector<Shape> kept;
  kept.reserve(shapes.size());
  for (Shape& s : shapes) {
    if (screenshot_math::rect_overlaps(shape_bounds(s), keep)) kept.push_back(std::move(s));
  }
  shapes = std::move(kept);
}

// 裁切：crop 是相对当前画布的子矩形（须已夹进画布）。把标注平移到新原点并丢弃界外项。
// 防的症状：裁切后「标注还停在旧位置」—— 用户看到标注整体偏移了裁掉的那一截。
inline void crop_shapes(std::vector<Shape>& shapes, const RectI& crop) {
  translate_shapes(shapes, -crop.x, -crop.y);
  drop_shapes_outside(shapes, RectI{0, 0, crop.w, crop.h});
}

// ───────────────────────── 文档（撤销 / 重做） ─────────────────────────

class Doc {
 public:
  int size() const { return static_cast<int>(shapes_.size()); }
  bool empty() const { return shapes_.empty(); }
  const std::vector<Shape>& shapes() const { return shapes_; }
  const Shape* at(int index) const {
    if (index < 0 || index >= size()) return nullptr;
    return &shapes_[static_cast<std::size_t>(index)];
  }

  int selected() const { return selected_; }

  // 选中某条标注。越界一律退成「无选中」（而不是保留一个指向不存在元素的下标 ——
  // 那个下标会在下一次绘制时被当成有效值读出去）。
  void select(int index) { selected_ = (index >= 0 && index < size()) ? index : -1; }

  // 新增。返回新标注下标（同时选中它，便于「画完立刻拖动」）。
  int add(const Shape& s) {
    push_undo();
    shapes_.push_back(s);
    selected_ = size() - 1;
    return selected_;
  }

  void remove(int index) {
    if (index < 0 || index >= size()) return;
    push_undo();
    shapes_.erase(shapes_.begin() + index);
    fix_selection_after_removal(index);
  }

  void move(int index, int dx, int dy) {
    if (index < 0 || index >= size()) return;
    if (dx == 0 && dy == 0) return;
    push_undo();
    translate_shape(shapes_[static_cast<std::size_t>(index)], dx, dy);
  }

  // 替换（拖动结束、文字改写、样式变更都走它）。旧值进撤销栈。
  void replace(int index, const Shape& s) {
    if (index < 0 || index >= size()) return;
    push_undo();
    shapes_[static_cast<std::size_t>(index)] = s;
    selected_ = index;
  }

  void clear() {
    if (shapes_.empty()) return;
    push_undo();
    shapes_.clear();
    selected_ = -1;
  }

  bool can_undo() const { return !undo_.empty(); }
  bool can_redo() const { return !redo_.empty(); }

  bool undo() {
    if (undo_.empty()) return false;
    redo_.push_back(shapes_);
    shapes_ = std::move(undo_.back());
    undo_.pop_back();
    clamp_selection();
    return true;
  }

  bool redo() {
    if (redo_.empty()) return false;
    undo_.push_back(shapes_);
    shapes_ = std::move(redo_.back());
    redo_.pop_back();
    clamp_selection();
    return true;
  }

 private:
  // 每次改动前压一份快照，并清空重做栈 —— 撤销后再画就是一条新的时间线，
  // 保留旧的重做分支会表现成「重做出来一条已经被撤掉的标注」。
  void push_undo() {
    undo_.push_back(shapes_);
    redo_.clear();
  }

  void fix_selection_after_removal(int removed) {
    if (selected_ == removed) {
      selected_ = (size() == 0) ? -1 : std::min(removed, size() - 1);
    } else if (selected_ > removed) {
      --selected_;
    }
    if (selected_ >= size()) selected_ = size() - 1;
  }

  void clamp_selection() {
    if (selected_ >= size()) selected_ = size() - 1;
    if (selected_ < -1) selected_ = -1;
  }

  std::vector<Shape> shapes_;
  std::vector<std::vector<Shape>> undo_;
  std::vector<std::vector<Shape>> redo_;
  int selected_ = -1;
};

}  // namespace gui::annot_math
