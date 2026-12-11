// 单元测试：长图编辑的画布视图变换（gui/canvas_view.h）。
// 该头刻意不 include <windows.h>，纯浮点/整数运算。
//
// 防的症状（都只有用户滚一下 / 缩一下才会暴露，离屏截图看不出来）：
//   · Ctrl+滚轮缩放后光标下的画布点跑了 —— 用户以为自己在缩放，实际画面在平移，
//     标注全画到错误位置；
//   · pan 越界露出黑边 —— 用户以为长图缺了一块；
//   · 滚轮步长按屏幕像素算 —— 放大后一格滚轮滚过的内容暴增，定位不到想标的行；
//   · 初始缩放把窄图放大到糊 —— 长图宽度等于选区宽时应当 1:1，不是铺满视口。
#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "gui/canvas_view.h"

namespace {

int g_fail = 0;

#define CHECK(cond, name)                                                     \
  do {                                                                        \
    if (cond) {                                                               \
      std::fprintf(stderr, "[PASS] %s\n", name);                              \
    } else {                                                                  \
      std::fprintf(stderr, "[FAIL] %s\n", name);                              \
      ++g_fail;                                                               \
    }                                                                         \
  } while (0)

namespace cv = gui::canvas_view;

bool near_int(int a, int b, int tol) { return std::abs(a - b) <= tol; }

// ───────────────────────── 初始视图 ─────────────────────────

void test_fit_width() {
  cv::View v;
  v.cw = 2000;
  v.ch = 30000;
  v.vw = 1000;
  v.vh = 800;
  cv::fit_width(v);
  CHECK(std::fabs(v.zoom - 0.5) < 1e-9, "画布比视口宽：按宽度缩小（2000 -> 1000 是 0.5）");
  CHECK(v.pan_x == 0 && v.pan_y == 0, "初始视图回到画布顶部");

  cv::View narrow;
  narrow.cw = 500;
  narrow.ch = 9000;
  narrow.vw = 1000;
  narrow.vh = 800;
  cv::fit_width(narrow);
  CHECK(std::fabs(narrow.zoom - 1.0) < 1e-9, "画布比视口窄：不放大（1:1，放大只会糊）");

  cv::View empty;
  empty.vw = 1000;
  empty.vh = 800;
  cv::fit_width(empty);
  CHECK(std::fabs(empty.zoom - 1.0) < 1e-9, "画布尺寸未就绪（0 宽）时回退到 1:1，不除零");
}

// ───────────────────────── 坐标互逆 ─────────────────────────

void test_roundtrip() {
  cv::View v;
  v.cw = 1200;
  v.ch = 20000;
  v.vw = 800;
  v.vh = 600;
  v.zoom = 0.5;
  v.pan_x = 100;
  v.pan_y = 200;

  const cv::PointI anchors[] = {{0, 0}, {1, 1}, {399, 299}, {800, 600}, {7, 555}};
  bool ok = true;
  for (const cv::PointI& a : anchors) {
    const cv::PointI c = cv::canvas_at(v, a);
    const cv::PointI back = cv::canvas_at(v, cv::screen_at(v, c));
    ok = ok && near_int(back.x, c.x, 1) && near_int(back.y, c.y, 1);
  }
  CHECK(ok, "视口 <-> 画布换算互逆（误差 <= 1 像素）");

  // 缩放后的换算：1 屏幕像素 = 1/zoom 画布像素。
  v.zoom = 2.0;
  v.pan_x = 0;
  v.pan_y = 0;
  const cv::PointI c = cv::canvas_at(v, cv::PointI{100, 40});
  CHECK(c.x == 50 && c.y == 20, "放大 2 倍时屏幕 100px 对应画布 50px");
}

// ───────────────────────── 锚点缩放 ─────────────────────────

void test_zoom_at_keeps_anchor() {
  cv::View v;
  v.cw = 4000;
  v.ch = 40000;
  v.vw = 800;
  v.vh = 600;
  v.zoom = 1.0;
  v.pan_x = 1500;
  v.pan_y = 20000;

  const cv::PointI anchor{250, 300};
  const cv::PointI before = cv::canvas_at(v, anchor);

  cv::zoom_at(v, anchor, 1.3);
  const cv::PointI after_in = cv::canvas_at(v, anchor);
  CHECK(near_int(after_in.x, before.x, 1) && near_int(after_in.y, before.y, 1),
        "放大后光标下的画布点不动（否则用户每缩一次手就跑了）");

  cv::zoom_at(v, anchor, 0.7);
  const cv::PointI after_out = cv::canvas_at(v, anchor);
  CHECK(near_int(after_out.x, before.x, 1) && near_int(after_out.y, before.y, 1),
        "缩小后光标下的画布点同样不动");

  // 连续缩放不能累积漂移。
  for (int i = 0; i < 20; ++i) cv::zoom_at(v, anchor, 1.1);
  for (int i = 0; i < 20; ++i) cv::zoom_at(v, anchor, 1.0 / 1.1);
  const cv::PointI after_many = cv::canvas_at(v, anchor);
  CHECK(near_int(after_many.x, before.x, 2) && near_int(after_many.y, before.y, 2),
        "连续放大再缩小 20 次后锚点仍在原位（无累积漂移）");

  // 靠边时锚点无法保持：缩小要露出画布左上的黑边，此时以 clamp（不露黑边）为准。
  cv::View edge;
  edge.cw = 1200;
  edge.ch = 20000;
  edge.vw = 800;
  edge.vh = 600;
  edge.zoom = 1.0;
  edge.pan_x = 0;
  cv::zoom_at(edge, cv::PointI{100, 100}, 0.5);
  CHECK(edge.pan_x == 0, "靠左边界缩小时 pan 夹在 0（宁可不保锚点，也不露黑边）");
}

void test_zoom_limits() {
  cv::View v;
  v.cw = 1000;
  v.ch = 10000;
  v.vw = 800;
  v.vh = 600;
  v.zoom = 1.0;

  for (int i = 0; i < 40; ++i) cv::zoom_at(v, cv::PointI{400, 300}, 2.0);
  CHECK(std::fabs(v.zoom - cv::kMaxZoom) < 1e-9, "放大夹在上限 kMaxZoom");
  for (int i = 0; i < 80; ++i) cv::zoom_at(v, cv::PointI{400, 300}, 0.5);
  CHECK(std::fabs(v.zoom - cv::kMinZoom) < 1e-9, "缩小夹在下限 kMinZoom");
}

// ───────────────────────── pan 夹紧 ─────────────────────────

void test_clamp_pan() {
  cv::View v;
  v.cw = 2000;
  v.ch = 5000;
  v.vw = 1000;
  v.vh = 800;
  v.zoom = 1.0;

  v.pan_x = -100;
  v.pan_y = -50;
  cv::clamp_pan(v);
  CHECK(v.pan_x == 0 && v.pan_y == 0, "pan 为负时夹到 0（左上角不留黑边）");

  v.pan_x = 99999;
  v.pan_y = 99999;
  cv::clamp_pan(v);
  CHECK(v.pan_x == 1000 && v.pan_y == 4200, "pan 超出右下时夹到画布边界");

  // 放大后视口在画布坐标里变小，可滚范围随之变大。
  v.zoom = 2.0;
  v.pan_x = 99999;
  v.pan_y = 99999;
  cv::clamp_pan(v);
  CHECK(v.pan_x == 1500 && v.pan_y == 4600, "放大 2 倍后可滚范围按画布像素重算");

  // 画布比视口小时只能对齐左上（不能居中：居中会让坐标换算随缩放跳变）。
  cv::View small;
  small.cw = 300;
  small.ch = 200;
  small.vw = 800;
  small.vh = 600;
  small.zoom = 1.0;
  small.pan_x = 50;
  small.pan_y = 50;
  cv::clamp_pan(small);
  CHECK(small.pan_x == 0 && small.pan_y == 0, "画布小于视口时 pan 固定为 0");
}

// ───────────────────────── 对准指定行 ─────────────────────────

void test_scroll_to_row() {
  cv::View v;
  v.cw = 1000;
  v.ch = 20000;
  v.vw = 800;
  v.vh = 900;
  v.zoom = 1.0;

  cv::scroll_to_row(v, 5000);
  // 900 / 3 = 300：目标行落在视口上部 1/3 处。
  CHECK(v.pan_y == 4700, "目标行放在视口上部 1/3（5000 - 300）");

  cv::scroll_to_row(v, 0);
  CHECK(v.pan_y == 0, "目标行在顶部时不出现负 pan");

  cv::scroll_to_row(v, 19999);
  CHECK(v.pan_y == 20000 - 900, "目标行在底部时夹紧到画布末尾");

  // 缩放后 1/3 的余量按画布像素算（不是屏幕像素）。
  v.zoom = 2.0;
  cv::scroll_to_row(v, 5000);
  CHECK(v.pan_y == 5000 - 150, "放大 2 倍后余量按画布像素折算（900/2/3 = 150）");

  // 画布比视口短：对齐左上，和 clamp_pan 同一语义。
  cv::View small;
  small.cw = 400;
  small.ch = 300;
  small.vw = 800;
  small.vh = 600;
  small.zoom = 1.0;
  cv::scroll_to_row(small, 200);
  CHECK(small.pan_y == 0, "画布比视口短时 pan 夹在 0");
}

// ───────────────────────── 滚轮 ─────────────────────────

void test_scroll_step() {
  cv::View v;
  v.vw = 800;
  v.vh = 800;
  v.zoom = 1.0;
  CHECK(cv::scroll_step(v, 120) == -200, "1:1 时一格滚轮向上滚 1/4 视口（-200）");
  CHECK(cv::scroll_step(v, -120) == 200, "向下滚是正值");

  v.zoom = 0.5;
  CHECK(cv::scroll_step(v, 120) == -400, "缩小一半后同样一格滚过 2 倍的画布行（内容量一致）");

  v.zoom = 2.0;
  CHECK(cv::scroll_step(v, 120) == -100, "放大 2 倍后一格只滚 100 画布行（便于精确定位）");

  CHECK(cv::scroll_step(v, 0) == 0, "没有滚动量时不移动");
}

// ───────────────────────── 可见源矩形 ─────────────────────────

void test_visible_src() {
  cv::View v;
  v.cw = 1000;
  v.ch = 5000;
  v.vw = 500;
  v.vh = 400;
  v.zoom = 1.0;
  v.pan_x = 100;
  v.pan_y = 200;

  cv::RectI r = cv::visible_src(v);
  CHECK(r.x == 100 && r.y == 200 && r.w == 500 && r.h == 400, "1:1 时可见源矩形 = pan + 视口大小");

  v.pan_y = 4800;  // 夹紧后的底部
  r = cv::visible_src(v);
  CHECK(r.y == 4800 && r.h == 200, "滚到底时可见源矩形被画布高度截断（不越界采样）");

  v.zoom = 0.5;
  v.pan_x = 0;
  v.pan_y = 0;
  r = cv::visible_src(v);
  CHECK(r.x == 0 && r.y == 0 && r.w == 1000 && r.h == 800, "缩小一半时可见源矩形放大一倍");

  v.zoom = 2.0;
  r = cv::visible_src(v);
  CHECK(r.w == 250 && r.h == 200, "放大 2 倍时可见源矩形缩小一半（只重采样看得见的部分）");
}

}  // namespace

int main() {
  auto run = [](const char* name, void (*fn)()) {
    std::fprintf(stderr, "--> %s\n", name);
    fn();
    std::fprintf(stderr, "<-- %s done\n", name);
  };
  run("test_fit_width", test_fit_width);
  run("test_roundtrip", test_roundtrip);
  run("test_zoom_at_keeps_anchor", test_zoom_at_keeps_anchor);
  run("test_zoom_limits", test_zoom_limits);
  run("test_clamp_pan", test_clamp_pan);
  run("test_scroll_to_row", test_scroll_to_row);
  run("test_scroll_step", test_scroll_step);
  run("test_visible_src", test_visible_src);

  if (g_fail != 0) {
    std::fprintf(stderr, "\n%d check(s) FAILED\n", g_fail);
    return 1;
  }
  std::fprintf(stderr, "\nall checks passed\n");
  return 0;
}
