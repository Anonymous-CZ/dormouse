// 单元测试：截图选区 / 覆盖层几何的纯逻辑（gui/screenshot_math.h）。
// 该头刻意不 include <windows.h>，也不依赖 GDI+ —— 覆盖层绘制、命中测试、窗口过程
// 三处共用同一份换算，任何一处漂移都会表现为「手柄画在这里、拖的却是那里」。
//
// 覆盖点：选区规范化与夹紧、8 手柄几何与命中、手柄拖动缩放的最小尺寸、方向键微移、
// 工具栏锚定（上/下/内侧回退）、放大镜取样矩形、文案格式化、虚屏联合矩形与脏矩形合并、
// 候选链悬停跟随（3.35.6 的「指向即选」与滚轮守卫语义）、长截图缩略图滚动条的行↔像素
// 映射与跳转状态机（3.35.8：stall 复位、lost 不误判停手、每拍刻度数）。
// DXGI 设备只在连续截图间复用，防止探测一次就常驻，或心跳误回收正在使用的设备。
//
// 写法约定与 test_hotkey_math.cpp 一致：带聚合初始化的断言要再加一层括号
// （预处理器不把花括号当分组符，逗号会被当成宏参数分隔符）。
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

#include "gui/screenshot_math.h"
#include "screenshot/device_cache_lifetime.h"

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

namespace sm = gui::screenshot_math;
using sm::Handle;
using sm::PointI;
using sm::RectI;

void test_device_cache_lifetime() {
  screenshot::dxgi::DeviceCacheLifetime cache;
  auto heartbeat_can_release = [&](std::uint64_t now) {
    bool expired = true;
    std::jthread heartbeat([&] { expired = cache.try_expire(now).owns_lock(); });
    heartbeat.join();
    return expired;
  };
  CHECK(!cache.try_expire(99999), "未使用 DXGI 时心跳不触发清理");
  {
    auto use = cache.acquire();
    cache.mark_idle(0);
  }
  CHECK(!cache.try_expire(29999), "探测后不足 30 秒仍复用设备");
  {
    auto use = cache.acquire();
    CHECK(!heartbeat_can_release(60000), "跨过原期限的抓屏不会被另一个线程回收");
    cache.mark_idle(61000);
    CHECK(!heartbeat_can_release(91000), "期限已到但设备锁仍被占用时跳过本拍");
  }
  CHECK(!cache.try_expire(30000), "迟到的旧心跳不会误回收新缓存");
  CHECK(!cache.try_expire(90999), "连续抓屏从最后一次完成重新计时");
  CHECK(cache.try_expire(91000).owns_lock(), "空闲满 30 秒可独占回收设备");
  CHECK(!cache.try_expire(92000), "重复心跳不重复释放");
  {
    auto use = cache.acquire();
    cache.mark_idle(93000);
  }
  {
    auto shutdown = cache.acquire();
  }
  CHECK(!cache.try_expire(123000), "退出清理后没有挂起的回收");
  {
    auto use = cache.acquire();
    cache.mark_idle(124000);
  }
  CHECK(cache.try_expire(160000).owns_lock(), "重新创建后可在晚到的心跳上释放");
}

// ───────────────────────── 选区规范化 / 夹紧 ─────────────────────────

void test_normalize() {
  const RectI r = sm::normalize(PointI{300, 200}, PointI{100, 50});
  CHECK((r.x == 100 && r.y == 50 && r.w == 200 && r.h == 150), "反向拖拽被规范化成左上原点");

  const RectI same = sm::normalize(PointI{10, 10}, PointI{10, 10});
  CHECK(same.empty(), "零尺寸拖拽是空选区（不是 1×1）");
}

void test_clamp() {
  const RectI bounds{0, 0, 1920, 1080};
  const RectI partly = sm::clamp_to(RectI{-50, -50, 200, 200}, bounds);
  CHECK((partly.x == 0 && partly.y == 0 && partly.w == 150 && partly.h == 150),
        "越界选区被夹进虚屏（宽高同步收缩）");

  const RectI outside = sm::clamp_to(RectI{2000, 50, 100, 100}, bounds);
  CHECK(outside.empty(), "完全在虚屏外的选区退成空");

  const RectI inside = sm::clamp_to(RectI{100, 100, 200, 200}, bounds);
  CHECK((inside.x == 100 && inside.w == 200), "完全在界内的选区不被改动");
}

void test_contains() {
  const RectI r{10, 20, 100, 50};
  CHECK(r.contains(10, 20), "contains 含左上角（闭）");
  CHECK(!r.contains(110, 70), "contains 不含右下角（开）");
  CHECK(r.contains(109, 69), "contains 含右下角前一像素");
}

// ───────────────────────── 手柄 ─────────────────────────

void test_handle_geometry() {
  const RectI sel{100, 100, 400, 300};
  const auto hs = sm::handle_rects(sel, 8);
  CHECK(hs.size() == 8, "八个手柄");

  const RectI tl = hs[static_cast<int>(Handle::TopLeft)];
  CHECK((tl.x == 96 && tl.y == 96 && tl.w == 8 && tl.h == 8), "左上角手柄以角点为中心");

  const RectI mid = hs[static_cast<int>(Handle::Top)];
  CHECK((mid.x == 296 && mid.y == 96), "上边手柄以边中点为左上原点");

  const RectI br = hs[static_cast<int>(Handle::BottomRight)];
  CHECK((br.x == 496 && br.y == 396), "右下角手柄以角点为中心");
}

void test_handle_hit() {
  const RectI sel{100, 100, 400, 300};
  CHECK(sm::hit_handle(sel, PointI{500, 400}, 8, 12) == Handle::BottomRight,
        "点右下角命中 BottomRight");
  CHECK(sm::hit_handle(sel, PointI{100, 100}, 8, 12) == Handle::TopLeft,
        "点左上角命中 TopLeft");
  CHECK(sm::hit_handle(sel, PointI{300, 250}, 8, 12) == Handle::None,
        "点选区内部不命中手柄");

  // 小选区：左右手柄重叠，必须按「离哪个中心更近」判定，不能靠遍历顺序撞一个。
  const RectI tiny{100, 100, 6, 6};
  CHECK(sm::hit_handle(tiny, PointI{101, 103}, 8, 12) == Handle::Left,
        "小选区点左侧命中 Left（最近中心）");
  CHECK(sm::hit_handle(tiny, PointI{105, 103}, 8, 12) == Handle::Right,
        "小选区点右侧命中 Right（最近中心）");
}

void test_resize() {
  const RectI sel{100, 100, 400, 300};
  const RectI bounds{0, 0, 1920, 1080};

  const RectI grew = sm::resize_by_handle(sel, Handle::BottomRight, 20, 10, 4, bounds);
  CHECK((grew.x == 100 && grew.y == 100 && grew.w == 420 && grew.h == 310),
        "拖右下角只改宽高");

  const RectI moved = sm::resize_by_handle(sel, Handle::TopLeft, 10, 20, 4, bounds);
  CHECK((moved.x == 110 && moved.y == 120 && moved.w == 390 && moved.h == 280),
        "拖左上角保持右下角不动");

  const RectI shrunk = sm::resize_by_handle(sel, Handle::BottomRight, -1000, -1000, 4, bounds);
  CHECK((shrunk.w == 4 && shrunk.h == 4), "最小尺寸兜底（1×1 的选区抓不住手柄）");

  const RectI flipped = sm::resize_by_handle(sel, Handle::Left, 1000, 0, 4, bounds);
  CHECK((flipped.x == 496 && flipped.w == 4), "拖过右边界时停在最小尺寸，不翻转");

  const RectI out = sm::resize_by_handle(RectI{0, 0, 100, 100}, Handle::TopLeft, -50, -50, 4,
                                        bounds);
  CHECK((out.x == 0 && out.y == 0 && out.w == 100 && out.h == 100), "缩放不越出虚屏");
}

// ───────────────────────── 方向键微移 ─────────────────────────

void test_nudge() {
  const RectI bounds{0, 0, 1920, 1080};
  CHECK(sm::nudge_step(false) == 1, "方向键步进 1px");
  CHECK(sm::nudge_step(true) == 10, "Shift + 方向键步进 10px");

  const RectI r{10, 10, 100, 100};
  const RectI left = sm::nudge(r, -20, 0, bounds);
  CHECK((left.x == 0 && left.w == 100), "左移撞边不缩框");

  const RectI right = sm::nudge(r, 5000, 0, bounds);
  CHECK(right.x == 1820, "右移夹到虚屏右边");

  const RectI up = sm::nudge(r, 0, -4, bounds);
  CHECK((up.y == 6 && up.h == 100), "上移");
}

// ───────────────────────── 工具栏锚定 ─────────────────────────

void test_toolbar_anchor() {
  const RectI screen{0, 0, 1920, 1080};
  const int gap = 8;
  const sm::SizeI bar{600, 44};

  const RectI below = sm::anchor_toolbar(RectI{100, 100, 400, 200}, bar, screen, gap);
  CHECK(below.y == 308, "空间够时工具栏在选区下方");

  const RectI above = sm::anchor_toolbar(RectI{100, 900, 400, 150}, bar, screen, gap);
  CHECK(above.y == 900 - 44 - 8, "下方放不下时翻到选区上方");

  // 上下都放不下（小屏幕上选区几乎占满高度）→ 塞进选区内部。
  const RectI tiny_screen{0, 0, 400, 200};
  const RectI inside =
      sm::anchor_toolbar(RectI{100, 20, 40, 160}, {300, 44}, tiny_screen, gap);
  CHECK((inside.y >= 20 && inside.y + inside.h <= 180), "上下都放不下时塞进选区内部");
  CHECK((inside.x >= 0 && inside.right() <= 400), "工具栏横向夹进屏幕");
}

// ───────────────────────── 放大镜 ─────────────────────────

void test_magnifier() {
  const RectI screen{0, 0, 1920, 1080};
  const RectI src = sm::magnifier_source(PointI{500, 400}, 25, 19, screen);
  CHECK((src.w == 25 && src.h == 19), "放大镜取样 25×19 像素");
  CHECK((src.x == 500 - 12 && src.y == 400 - 9), "取样以光标为中心");

  const RectI corner = sm::magnifier_source(PointI{0, 0}, 25, 19, screen);
  CHECK((corner.x == 0 && corner.y == 0), "屏幕左上角取样不越界");
  CHECK((corner.w == 25 && corner.h == 19), "夹紧后尺寸不变（错位而不缩窗）");
}

// ───────────────────────── 文案 ─────────────────────────

void test_labels() {
  CHECK_STR(sm::size_label(1234, 567), "1234 × 567", "尺寸文案用乘号分隔");
  CHECK_STR(sm::coord_label(100, 200), "(100, 200)", "坐标文案");
  CHECK_STR(sm::hex_label(0x12AB34), "#12AB34", "HEX 大写六位");
  CHECK_STR(sm::rgb_label(0x12AB34), "18, 171, 52", "RGB 十进制");

  const RectI one{7, 9, 1, 1};
  CHECK_STR(sm::selection_label(one), "1 × 1  (7, 9)", "选区标签合并尺寸与坐标");
}

// ───────────────────────── 虚屏 / 脏矩形 ─────────────────────────

void test_virtual_bounds() {
  const RectI monitors[] = {RectI{0, 0, 1920, 1080}, RectI{1920, 0, 2560, 1440}};
  const RectI v = sm::virtual_bounds(monitors, 2);
  CHECK((v.x == 0 && v.y == 0 && v.w == 4480 && v.h == 1440), "双屏联合矩形");

  const RectI left[] = {RectI{-1920, 0, 1920, 1080}, RectI{0, 0, 1920, 1080}};
  const RectI v2 = sm::virtual_bounds(left, 2);
  CHECK((v2.x == -1920 && v2.w == 3840), "负原点（副屏在左）联合矩形");

  const RectI empty = sm::virtual_bounds(nullptr, 0);
  CHECK(empty.empty(), "没有显示器时返回空矩形");
}

void test_dirty_merge() {
  const RectI a{10, 10, 50, 50};
  const RectI b{100, 100, 20, 20};
  CHECK(!sm::rect_overlaps(a, b), "不相交不合并");

  const RectI c{40, 40, 30, 30};
  CHECK(sm::rect_overlaps(a, c), "相交则合并（放大镜跟随只重绘并集）");
  const RectI u = sm::rect_union(a, c);
  CHECK((u.x == 10 && u.y == 10 && u.w == 60 && u.h == 60), "并集几何");

  const RectI grow{20, 20, 10, 10};
  const RectI inflated = sm::inflate(grow, 4);
  CHECK((inflated.x == 16 && inflated.w == 18), "inflate 四周外扩（描边不被裁掉）");
}

// ───────────────────────── 候选链悬停跟随 ─────────────────────────

void test_pick_candidate() {
  // 整窗 → 面板 → 按钮，从大到小（chain 的真实排列顺序，索引 0 = 整窗）。
  const std::vector<RectI> chain = {RectI{0, 0, 1000, 800}, RectI{100, 100, 600, 500},
                                    RectI{150, 150, 100, 60}};

  // 防的症状：鼠标指向 VSCode 侧栏/按钮时选区停在整窗上，只能滚轮一格一格切。
  CHECK(sm::pick_candidate_index(chain, PointI{200, 180}, 4) == 2,
        "指向最深候选时跟随它（指向即选）");
  CHECK(sm::pick_candidate_index(chain, PointI{120, 120}, 4) == 1, "指向中间层时跟随中间层");
  CHECK(sm::pick_candidate_index(chain, PointI{50, 50}, 4) == 0, "光标回到外层时回退到整窗");
  CHECK(sm::pick_candidate_index(chain, PointI{800, 700}, 4) == 0, "光标只在整窗内时跟随整窗");

  // 防的症状：光标划到屏幕边缘空白处时选区闪回整窗（-1 = 调用方保留现状）。
  CHECK(sm::pick_candidate_index(chain, PointI{2000, 2000}, 4) == -1, "光标不在任何候选里");

  // DWM 扩展边框与 UIA 包围盒常有 1~2px 出入：容差内的边缘点仍算命中。
  CHECK(sm::pick_candidate_index(chain, PointI{149, 180}, 2) == 2, "容差内的边缘点仍命中最深候选");

  const std::vector<RectI> single = {RectI{0, 0, 800, 600}};
  CHECK(sm::pick_candidate_index(single, PointI{400, 300}, 4) == 0, "单候选链返回 0");

  const std::vector<RectI> none;
  CHECK(sm::pick_candidate_index(none, PointI{10, 10}, 4) == -1, "空链返回 -1");
}

void test_cursor_in_candidate() {
  const RectI win{0, 0, 1000, 800};
  CHECK(sm::cursor_in_candidate(win, PointI{500, 400}, 4), "光标在候选内");
  CHECK(sm::cursor_in_candidate(win, PointI{1004, 400}, 4), "容差内边缘算在内（滚轮守卫）");
  CHECK(!sm::cursor_in_candidate(win, PointI{1005, 400}, 4), "容差外不算（滚轮忽略）");
  CHECK(!sm::cursor_in_candidate(win, PointI{2000, 2000}, 4), "远处光标不在候选内");
}

void test_view_map() {
  // 防的症状：长图超过「条高 × 每像素行数」后，点条身跳到完全不同的内容、指示框也框错段
  //（3.35.6 的三处换算各用各的分母 rows / h / trows）。
  CHECK(sm::view_covered_rows(40, 10, 2) == 20, "覆盖行数 = 缩略图行数 × 每像素行数");
  // 尾部不足一个 band 的行没有缩略像素：映射必须与内容一致（旧版按 rows 封顶会多出一截，
  // 指示框就框在「还没拼进来」的行上）。
  CHECK(sm::view_used_rows(15, 10, 2) == 7, "可用缩略行 = rows / band 向下取整");
  CHECK(sm::view_covered_rows(15, 10, 2) == 14, "覆盖行数按取整后的缩略行算");
  CHECK(sm::view_used_rows(15, 3, 2) == 3, "缩略图还没长够时按 thumb_rows 封顶");
  CHECK(sm::view_covered_rows(15, 3, 2) == 6, "此时只覆盖到已采样的部分");
  CHECK(sm::view_covered_rows(0, 10, 2) == 0, "空画布返回 0");
  CHECK(sm::view_covered_rows(40, 0, 2) == 0, "缩略图还没内容时返回 0");

  CHECK(sm::view_row_at_y(0, 10, 20) == 0, "条顶 = 第 0 行");
  CHECK(sm::view_row_at_y(9, 10, 20) == 18, "条底落在覆盖范围最后一段");
  CHECK(sm::view_row_at_y(10, 10, 20) == 18, "y 越界钳到最后一行");
  CHECK(sm::view_row_at_y(-5, 10, 20) == 0, "y 负值钳到第 0 行");

  // 点击位置 ⇄ 指示框必须是同一映射（互逆），否则「点下去跳到的地方与框对不上」。
  for (int y = 0; y < 10; ++y) {
    const int row = sm::view_row_at_y(y, 10, 20);
    const int back = sm::view_y_at_row(row, 10, 20);
    CHECK(std::abs(back - y) <= 1, "y → 行 → y 往返误差 ≤ 1px");
  }

  // 防的症状：指示框在长图里显示成整条高度（旧版按 shown/rows，长图后段框是错的）。
  CHECK(sm::view_box_height(4, 10, 20) == 2, "一屏 4 行 / 覆盖 20 行 → 条上 2px");
  CHECK(sm::view_box_height(0, 10, 20) == 2, "最小 2px（再小看不见）");
  CHECK(sm::view_box_height(500, 10, 20) == 10, "一屏比整张长图还高时钳到条高");
}

void test_jump_state() {
  // 防的症状：点击预览条「第一次能滚、之后怎么点都没反应」—— 3.35.7 的 jump_stall
  // 从不复位（jump_start / jump_stop 只清 jump_ticks），攒满一次就永久停手。
  CHECK(sm::jump_stall_next(6, false, false) == 7, "pos 未变且非 lost 时 stall 累加");
  CHECK(sm::jump_stall_next(19, true, false) == 0, "pos 变了就归零（下一次点击还能启动）");
  CHECK(sm::jump_stall_next(19, false, true) == 0, "lost 时 pos 是坏信息，不累计 stall");

  // 停手判据：到达 / 连续无变化 / 反转过多 / 拍数上限。
  CHECK(sm::jump_should_stop(100, 100, 0, 0, false, 20, 120, 0, 2), "到达目标即停");
  CHECK(sm::jump_should_stop(100, 102, 0, 0, false, 20, 120, 0, 2), "2 行内视为到达");
  CHECK(!sm::jump_should_stop(100, 103, 0, 10, false, 20, 120, 0, 2), "差 3 行还不算到达");
  CHECK(!sm::jump_should_stop(100, 500, 19, 10, false, 20, 120, 0, 2), "没到阈值继续发");
  CHECK(sm::jump_should_stop(100, 500, 20, 10, false, 20, 120, 0, 2), "非 lost 连续无变化停手");
  // 防的症状：跳转一次跨半屏必然 lost，页面明明在滚却被判「没动」而停手（3.35.7 的核心）。
  CHECK(!sm::jump_should_stop(100, 500, 999, 30, true, 20, 120, 0, 2), "lost 不按 stall 停手");
  CHECK(sm::jump_should_stop(100, 500, 0, 121, true, 20, 120, 0, 2), "lost 也有总拍数上限");
  CHECK(sm::jump_should_stop(100, 500, 0, 10, false, 20, 120, 3, 2), "过冲反转超限停手");

  // 每拍刻度数：远处多发、近处固定 1 个。近处还发多个就会过冲，闭环来回纠 = 震荡。
  CHECK(sm::jump_notches(0, 1000, 120) == 3, "远距离每拍封顶 3 个刻度");
  CHECK(sm::jump_notches(0, 100, 120) == 1, "一屏以内 1 个刻度");
  CHECK(sm::jump_notches(0, 10, 120) == 1, "差一点也要发 1 个（不能发 0）");
}

}  // namespace

int main() {
  test_device_cache_lifetime();
  test_normalize();
  test_clamp();
  test_contains();
  test_handle_geometry();
  test_handle_hit();
  test_resize();
  test_nudge();
  test_toolbar_anchor();
  test_magnifier();
  test_labels();
  test_virtual_bounds();
  test_dirty_merge();
  test_pick_candidate();
  test_cursor_in_candidate();
  test_view_map();
  test_jump_state();

  if (g_fail != 0) {
    std::printf("\n%d check(s) FAILED\n", g_fail);
    return 1;
  }
  std::printf("\nall checks passed\n");
  return 0;
}
