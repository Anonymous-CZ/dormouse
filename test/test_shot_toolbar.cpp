// 单元测试：截图工具条次序 / 快捷键映射 + Lucide 路径解析（3.36.0）。
//
// 这些是纯逻辑：工具条次序与 Ctrl+1..9 的映射一旦在覆盖层和长截图里分叉，用户就会
// 遇到「Ctrl+1 在两处选中的不是同一个按钮」；Lucide 路径解析若漏了曲线/圆弧指令，
// 图标会静默缺一块。两处都在这里钉死。
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "gui/icons.h"
#include "gui/lucide_icons.h"
#include "gui/shot_toolbar_order.h"
#include "gui/svg_path.h"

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

namespace st = gui::shot_toolbar;
namespace am = gui::annot_math;
namespace svg = gui::svg_path;

void test_order_and_hotkeys() {
  CHECK(st::kBarOrderCount == 12, "工具条包含指针 + 11 个标注工具");
  CHECK(st::kBarHotkeyCount == 9, "Ctrl+1..9 共 9 个数字键");
  CHECK(st::bar_order_at(0) == st::kPointer, "最左格是指针/移动按钮");
  CHECK(st::bar_order_at(1) == static_cast<int>(am::Tool::Rect), "框选（矩形）在指针后");
  CHECK(st::bar_order_at(2) == static_cast<int>(am::Tool::Arrow), "箭头紧跟框选");
  CHECK(st::bar_order_at(5) == static_cast<int>(am::Tool::Pen), "画笔与箭头对调后落在原箭头位");
  CHECK(st::hotkey_target(0) == st::kPointer, "Ctrl+1 选中箭头（十字移动）按钮");
  CHECK(st::hotkey_target(1) == static_cast<int>(am::Tool::Rect), "Ctrl+2 选中矩形");
  CHECK(st::hotkey_target(2) == static_cast<int>(am::Tool::Arrow), "Ctrl+3 选中箭头");
  CHECK(st::hotkey_target(5) == static_cast<int>(am::Tool::Pen), "Ctrl+6 选中画笔");
  CHECK(st::hotkey_target(8) == static_cast<int>(am::Tool::Text), "Ctrl+9 选中文字");
  CHECK(st::order_index_of(st::kPointer) == 0, "指针的视觉序号为 0");
  CHECK(st::order_index_of(static_cast<int>(am::Tool::Lens)) == 11, "放大工具在第 12 格");

  // 11 个工具恰好各出现一次。
  bool seen[am::kToolCount] = {};
  for (int i = 0; i < st::kBarOrderCount; ++i) {
    const int v = st::bar_order_at(i);
    if (v < 0) continue;
    if (v < am::kToolCount) seen[v] = true;
  }
  bool all = true;
  for (int i = 0; i < am::kToolCount; ++i) all = all && seen[i];
  CHECK(all, "11 个工具在工具条里各出现一次");
}

bool finite_points(const svg::Polylines& polys) {
  if (polys.empty()) return false;
  for (const svg::Polyline& poly : polys) {
    if (poly.size() < 2) return false;
    for (const svg::Point& p : poly) {
      if (!std::isfinite(p.first) || !std::isfinite(p.second)) return false;
    }
  }
  return true;
}

void test_svg_parser() {
  const svg::Polylines line = svg::parse("M2 2h10v10H2z");
  CHECK(finite_points(line), "M/H/V/Z 可解析");
  CHECK(std::fabs(line[0].back().first - 2.0f) < 0.01f &&
            std::fabs(line[0].back().second - 2.0f) < 0.01f,
        "Z 闭合回起点");

  const svg::Polylines cubic = svg::parse("M0 0c0 10 10 10 10 0");
  CHECK(finite_points(cubic), "相对三次贝塞尔可解析");
  CHECK(std::fabs(cubic[0].back().first - 10.0f) < 0.05f &&
            std::fabs(cubic[0].back().second - 0.0f) < 0.05f,
        "三次贝塞尔终点正确");

  const svg::Polylines quad = svg::parse("M0 0q5 10 10 0");
  CHECK(finite_points(quad), "相对二次贝塞尔可解析");
  CHECK(std::fabs(quad[0].back().first - 10.0f) < 0.05f &&
            std::fabs(quad[0].back().second - 0.0f) < 0.05f,
        "二次贝塞尔终点正确");

  const svg::Polylines arc = svg::parse("M2 12a10 10 0 1 0 20 0");
  CHECK(finite_points(arc), "椭圆弧可解析");
  CHECK(std::fabs(arc[0].back().first - 22.0f) < 0.05f &&
            std::fabs(arc[0].back().second - 12.0f) < 0.05f,
        "椭圆弧终点正确");

  const svg::Polylines compact = svg::parse("M0 0a.5.5 0 0 0 .623.622");
  CHECK(finite_points(compact), "紧凑小数（.5.5 / .623.622）可解析");
}

void test_lucide_icons() {
  struct IconCase {
    const char* name;
    const char* d;
  };
  const IconCase cases[] = {
      {"move", gui::lucide_icons::MOVE},
      {"square", gui::lucide_icons::SQUARE},
      {"circle", gui::lucide_icons::CIRCLE},
      {"slash", gui::lucide_icons::SLASH},
      {"arrow-up-right", gui::lucide_icons::ARROW_UP_RIGHT},
      {"pencil", gui::lucide_icons::PENCIL},
      {"highlighter", gui::lucide_icons::HIGHLIGHTER},
      {"grid-3x3", gui::lucide_icons::GRID_3X3},
      {"type", gui::lucide_icons::TYPE},
      {"circle-dot", gui::lucide_icons::CIRCLE_DOT},
      {"zoom-in", gui::lucide_icons::ZOOM_IN},
      {"undo-2", gui::lucide_icons::UNDO_2},
      {"redo-2", gui::lucide_icons::REDO_2},
      {"copy", gui::lucide_icons::COPY},
      {"save", gui::lucide_icons::SAVE},
      {"pin", gui::lucide_icons::PIN},
      {"x", gui::lucide_icons::X},
      {"trash-2", gui::lucide_icons::TRASH_2},
  };
  for (const IconCase& c : cases) {
    const svg::Polylines polys = svg::parse(c.d);
    bool in_box = finite_points(polys);
    for (const svg::Polyline& poly : polys) {
      for (const svg::Point& p : poly) {
        if (p.first < -0.5f || p.first > 24.5f || p.second < -0.5f || p.second > 24.5f) {
          in_box = false;
        }
      }
    }
    const std::string label = std::string("Lucide ") + c.name + " 解析出 24×24 内几何";
    CHECK(in_box, label.c_str());
  }
}

void test_main_icons() {
  struct IconCase {
    const char* name;
    const char* d;
  };
  const IconCase cases[] = {
      {"HOME", gui::icons::HOME},         {"PLANS", gui::icons::PLANS},
      {"WAKE", gui::icons::WAKE},         {"POWER", gui::icons::POWER},
      {"MOON", gui::icons::MOON},         {"SUN", gui::icons::SUN},
      {"PLUS", gui::icons::PLUS},         {"CLOSE", gui::icons::CLOSE},
      {"CHECK", gui::icons::CHECK},       {"INFO", gui::icons::INFO},
      {"WARNING", gui::icons::WARNING},   {"ICON_ERROR", gui::icons::ICON_ERROR},
      {"CLOCK", gui::icons::CLOCK},       {"SNOOZE", gui::icons::SNOOZE},
      {"MENU", gui::icons::MENU},         {"CHEVRON", gui::icons::CHEVRON},
      {"DOWN", gui::icons::DOWN},         {"COPY", gui::icons::COPY},
      {"SHIELD", gui::icons::SHIELD},     {"TRASH", gui::icons::TRASH},
      {"TIMER", gui::icons::TIMER},       {"VOLUME", gui::icons::VOLUME},
      {"METRICS", gui::icons::METRICS},   {"SCREENSHOT", gui::icons::SCREENSHOT},
      {"SETTINGS", gui::icons::SETTINGS},
  };
  for (const IconCase& c : cases) {
    const svg::Polylines polys = gui::icons::parse(c.d);
    bool ok = finite_points(polys);
    for (const svg::Polyline& poly : polys) {
      for (const svg::Point& p : poly) {
        if (p.first < -0.5f || p.first > 24.5f || p.second < -0.5f || p.second > 24.5f) ok = false;
      }
    }
    const std::string label = std::string("主界面 Lucide ") + c.name + " 解析出 24×24 内几何";
    CHECK(ok, label.c_str());
  }
}

}  // namespace

int main() {
  test_order_and_hotkeys();
  test_svg_parser();
  test_lucide_icons();
  test_main_icons();
  if (g_fail != 0) {
    std::printf("%d check(s) failed\n", g_fail);
    return 1;
  }
  std::printf("all shot toolbar checks passed\n");
  return 0;
}
