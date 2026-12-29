// 单元测试：标注编辑的纯逻辑（gui/annot_math.h）。
// 该头刻意不 include <windows.h> / gdiplus：撤销栈、命中测试、序号自增这些语义
// 一旦放进 GDI+ 绘制函数里就再也测不了，而它们恰恰是「用户觉得标注乱跑」的根源。
//
// 覆盖点：11 个工具表、标注增删与撤销重做栈（含「撤销后再画清空重做」）、
// 顶层优先命中 + 容差、序号自增跳过已用号、拖动与撤销恢复、马赛克块尺寸归一、
// 马赛克草稿选中框判定、点到线段的距离（画笔轨迹命中）。
#include <cstdio>
#include <string>

#include "gui/annot_math.h"

namespace {

int g_fail = 0;

#define CHECK(cond, name)                                                     \
  do {                                                                        \
    if (cond) {                                                               \
      std::printf("[PASS] %s\n", name);                                       \
    } else {                                                                  \
      std::printf("[FAIL] %s\n", name);                                       \
      ++g_fail;                                                               \
    }                                                                         \
  } while (0)

#define CHECK_STR(actual, expected, name)                                     \
  do {                                                                        \
    const std::string a_ = (actual);                                          \
    const std::string e_ = (expected);                                        \
    if (a_ == e_) {                                                           \
      std::printf("[PASS] %s\n", name);                                       \
    } else {                                                                  \
      std::printf("[FAIL] %s (actual=\"%s\" expected=\"%s\")\n", name,        \
                  a_.c_str(), e_.c_str());                                    \
      ++g_fail;                                                               \
    }                                                                         \
  } while (0)

namespace am = gui::annot_math;
using am::Shape;
using am::Tool;
using gui::screenshot_math::PointI;
using gui::screenshot_math::RectI;

Shape make_rect(int x, int y, int w, int h) {
  Shape s;
  s.tool = Tool::Rect;
  s.rect = RectI{x, y, w, h};
  return s;
}

// ───────────────────────── 工具表 ─────────────────────────

void test_tools() {
  CHECK(am::kToolCount == 11, "11 个标注工具");
  CHECK_STR(am::tool_label(Tool::Rect), "矩形", "矩形标签");
  CHECK_STR(am::tool_label(Tool::Mosaic), "马赛克", "马赛克标签");
  CHECK_STR(am::tool_label(Tool::Lens), "放大", "放大标注标签");
  CHECK(am::is_drag_tool(Tool::Pen), "画笔是拖拽工具");
  CHECK(!am::is_drag_tool(Tool::Arrow), "箭头是两点工具（不是自由轨迹）");

  // 工具 → 配置串必须能原样读回（落盘「上次用的工具」用）。
  for (int i = 0; i < am::kToolCount; ++i) {
    const Tool t = static_cast<Tool>(i);
    const std::string key = am::tool_key(t);
    CHECK(am::tool_from_key(key) == t, am::tool_label(t));
  }
}

// ───────────────────────── 撤销 / 重做 ─────────────────────────

void test_history() {
  am::Doc doc;
  CHECK(!doc.can_undo(), "空文档不可撤销");
  CHECK(!doc.can_redo(), "空文档不可重做");

  doc.add(make_rect(10, 10, 50, 50));
  CHECK(doc.size() == 1, "add 后 1 个标注");
  CHECK(doc.can_undo(), "add 后可撤销");

  CHECK(doc.undo(), "undo 返回 true");
  CHECK(doc.size() == 0, "undo 回到空文档");
  CHECK(doc.can_redo(), "undo 后可重做");

  CHECK(doc.redo(), "redo 返回 true");
  CHECK(doc.size() == 1, "redo 恢复标注");

  doc.undo();
  doc.add(make_rect(1, 2, 3, 4));
  CHECK(!doc.can_redo(), "撤销后再画一条会清空重做栈（分叉不保留）");
  CHECK(doc.size() == 1, "新画的标注是唯一一条");
}

void test_remove_and_undo() {
  am::Doc doc;
  doc.add(make_rect(0, 0, 10, 10));
  doc.add(make_rect(20, 20, 10, 10));
  doc.remove(0);
  CHECK(doc.size() == 1, "remove 后剩 1 条");
  CHECK(doc.undo(), "remove 可撤销");
  CHECK(doc.size() == 2, "撤销 remove 恢复 2 条");
  CHECK((doc.shapes()[0].rect.x == 0), "恢复后的顺序与原顺序一致");
}

void test_move_and_undo() {
  am::Doc doc;
  doc.add(make_rect(10, 10, 50, 50));
  doc.move(0, 7, -3);
  CHECK((doc.shapes()[0].rect.x == 17 && doc.shapes()[0].rect.y == 7), "拖动改包围盒");
  doc.undo();
  CHECK((doc.shapes()[0].rect.x == 10), "撤销拖动回到原位");
}

void test_selection_fixup() {
  am::Doc doc;
  doc.add(make_rect(0, 0, 10, 10));
  doc.add(make_rect(20, 20, 10, 10));
  doc.select(1);
  doc.remove(0);
  CHECK(doc.selected() == 0, "删掉前面的标注后选中下标跟着修正");

  doc.remove(0);
  CHECK(doc.selected() == -1, "删空后选中下标为 -1");

  doc.select(5);
  CHECK(doc.selected() == -1, "越界选中被夹成「无选中」");
}

// ───────────────────────── 序号 ─────────────────────────

void test_next_number() {
  CHECK(am::next_number({}) == 1, "空文档序号从 1 开始");

  std::vector<Shape> shapes;
  Shape n1;
  n1.tool = Tool::Number;
  n1.number = 1;
  Shape n3;
  n3.tool = Tool::Number;
  n3.number = 3;
  Shape rect = make_rect(0, 0, 5, 5);
  shapes = {n1, rect, n3};
  CHECK(am::next_number(shapes) == 4, "序号取最大已用号 + 1");

  shapes.push_back(n1);  // 重复号（撤销后重画可能撞号）
  CHECK(am::next_number(shapes) == 4, "重复号不影响自增结果");
}

// ───────────────────────── 命中测试 ─────────────────────────

void test_hit() {
  std::vector<Shape> shapes = {make_rect(0, 0, 100, 100), make_rect(50, 50, 100, 100)};
  CHECK(am::hit_shape(shapes, PointI{60, 60}, 0) == 1, "重叠处命中后画的（顶层优先）");
  CHECK(am::hit_shape(shapes, PointI{10, 10}, 0) == 0, "只在第一个内命中第一个");
  CHECK(am::hit_shape(shapes, PointI{300, 300}, 0) == -1, "空白处不命中");

  CHECK(am::hit_shape(shapes, PointI{98, 50}, 3) == 1, "容差内命中（描边抓得住）");
  CHECK(am::hit_shape(shapes, PointI{300, 300}, 400) == 1, "容差过大仍按顶层优先");

  // 画笔轨迹：包围盒内的空白角落不该命中（否则整块区域都点不动）。
  Shape pen;
  pen.tool = Tool::Pen;
  pen.pts = {PointI{0, 0}, PointI{100, 100}};
  pen.thickness = 3;
  std::vector<Shape> pens = {pen};
  CHECK(am::hit_shape(pens, PointI{50, 50}, 2) == 0, "画笔轨迹上的点命中");
  CHECK(am::hit_shape(pens, PointI{0, 100}, 2) == -1, "画笔包围盒的空白角不命中");
}

void test_point_seg_distance() {
  CHECK(am::point_seg_distance(PointI{5, 3}, PointI{0, 0}, PointI{10, 0}) == 3,
        "垂足在线段内：距离为垂距");
  CHECK(am::point_seg_distance(PointI{20, 0}, PointI{0, 0}, PointI{10, 0}) == 10,
        "垂足在线段外：距离为到端点");
  CHECK(am::point_seg_distance(PointI{0, 0}, PointI{0, 0}, PointI{0, 0}) == 0,
        "退化线段（单点）距离为点距");
}

// ───────────────────────── 几何 ─────────────────────────

void test_bounds() {
  Shape pen;
  pen.tool = Tool::Pen;
  pen.pts = {PointI{10, 40}, PointI{30, 10}, PointI{-5, 20}};
  const RectI b = am::shape_bounds(pen);
  CHECK((b.x == -5 && b.y == 10 && b.w == 35 && b.h == 30), "画笔包围盒含所有轨迹点");

  Shape text;
  text.tool = Tool::Text;
  text.rect = RectI{100, 100, 80, 20};
  const RectI tb = am::shape_bounds(text);
  CHECK((tb.x == 100 && tb.w == 80), "文字用矩形定位");

  Shape line;
  line.tool = Tool::Line;
  line.pts = {PointI{50, 50}, PointI{10, 20}};
  const RectI lb = am::shape_bounds(line);
  CHECK((lb.x == 10 && lb.y == 20 && lb.w == 40 && lb.h == 30), "两点工具包围盒反向也没问题");
}

void test_mosaic_block() {
  CHECK(am::mosaic_block(1) == 2, "最细马赛克块不小于 2px");
  CHECK(am::mosaic_block(3) == 6, "块尺寸随粗细线性增长");
  CHECK(am::mosaic_block(100) == 32, "块尺寸有上限（大选区不糊成一团）");
}

void test_draft_outline() {
  // 马赛克草稿没有自己的描边，不画选中框的话拖动中看不到框到哪了（松手被选中才出现）。
  CHECK(am::draft_needs_outline(Tool::Mosaic), "马赛克草稿要画虚线选中框");
  CHECK(!am::draft_needs_outline(Tool::Rect) && !am::draft_needs_outline(Tool::Ellipse) &&
            !am::draft_needs_outline(Tool::Lens) && !am::draft_needs_outline(Tool::Spot),
        "自带描边的工具草稿不额外画选中框");
}

void test_clamp_shape() {
  const RectI sel{100, 100, 200, 200};
  const RectI inside = am::clamp_to_selection(RectI{120, 120, 50, 50}, sel);
  CHECK((inside.x == 120 && inside.w == 50), "界内标注不被改动");

  const RectI overflowing = am::clamp_to_selection(RectI{50, 50, 400, 400}, sel);
  CHECK((overflowing.x == 100 && overflowing.y == 100 && overflowing.w == 200 &&
         overflowing.h == 200),
        "越界标注被夹进选区");
}

void test_crop_shapes() {
  // 防的症状：贴图裁切后标注停在旧位置（整体偏移了被裁掉的那一截），
  // 或界外标注还留着、绘制时在缓冲边界外白白占内存。
  std::vector<Shape> shapes;
  Shape a;  // 完全在裁切框内，裁切后应整体左移/上移
  a.tool = Tool::Rect;
  a.rect = RectI{120, 130, 40, 30};
  shapes.push_back(a);

  Shape b;  // 部分相交（跨过裁切右边），应保留
  b.tool = Tool::Ellipse;
  b.rect = RectI{180, 120, 60, 40};
  shapes.push_back(b);

  Shape c;  // 完全在裁切框外，应丢弃
  c.tool = Tool::Text;
  c.rect = RectI{400, 400, 20, 20};
  shapes.push_back(c);

  const RectI crop{100, 100, 120, 100};  // 新画布 120x100，原点移到 (100,100)
  am::crop_shapes(shapes, crop);

  CHECK(shapes.size() == 2, "裁切丢弃完全界外的标注、保留相交的");
  CHECK((shapes.size() >= 1 && shapes[0].rect.x == 20 && shapes[0].rect.y == 30),
        "裁切后界内标注平移到新原点");

  // 轨迹类工具（画笔）裁切后 pts 一起平移。
  std::vector<Shape> track;
  Shape pen;
  pen.tool = Tool::Pen;
  pen.pts = {PointI{110, 110}, PointI{150, 160}};
  track.push_back(pen);
  am::crop_shapes(track, RectI{100, 100, 200, 200});
  CHECK((track.size() == 1 && track[0].pts[0].x == 10 && track[0].pts[1].y == 60),
        "裁切后轨迹类工具的 pts 一起平移");
}

}  // namespace

int main() {
  test_tools();
  test_history();
  test_remove_and_undo();
  test_move_and_undo();
  test_selection_fixup();
  test_next_number();
  test_hit();
  test_point_seg_distance();
  test_bounds();
  test_mosaic_block();
  test_draft_outline();
  test_clamp_shape();
  test_crop_shapes();

  if (g_fail != 0) {
    std::printf("\n%d check(s) FAILED\n", g_fail);
    return 1;
  }
  std::printf("\nall checks passed\n");
  return 0;
}
