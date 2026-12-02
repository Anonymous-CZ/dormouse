// 单元测试：置顶倒计时浮层的几何与文案纯逻辑（gui/power_alert_math.h）。
//
// 覆盖点（这些都是「画出来看一眼觉得没问题、换台机器/换个状态就错位」的契约）：
//   - 两种状态（立即动作倒计时 / 计划提醒）的按钮数量与文案：提醒态必须有两个按钮，
//     立即态只有一个「取消」—— 少了「取消」，用户就只能干看着电脑关机；
//   - 远程来源徽章：只有远程指令才出现（本机点击弹「来自远程指令」是明显的谎话）；
//   - 卡片居中偏上 + 工作区钳制：多屏负坐标（副屏在主屏左侧）、小屏（卡片比工作区还大）、
//     正常屏三种情况的落点都要在可见范围内；
//   - 进度比例：钳制到 [0,1]，且不能出现除零（total 为 0 时返回 0）。
#include <cstdio>
#include <string>

#include "gui/power_alert_math.h"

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

namespace m = gui::power_alert_math;

// 立即动作态：一个「取消」按钮、没有「知道了」、标题带动作名。
void test_countdown_state() {
  const m::Card c = m::layout(/*remind=*/false);
  CHECK(c.has_secondary == false, "立即动作态只有主按钮");
  CHECK(c.secondary.w == 0.0f, "立即动作态次按钮占位为 0");
  CHECK(std::string(m::primary_label(false)) == "取消", "立即动作态主按钮是「取消」");
  CHECK(m::title(false, "hibernate") == "即将休眠", "休眠标题");
  CHECK(m::title(false, "sleep") == "即将睡眠", "睡眠标题");
  CHECK(m::title(false, "") == "即将休眠", "空动作回退休眠");
  CHECK(m::caption(false, "sleep") == "秒后进入睡眠", "倒计时说明带动作名");
  CHECK(m::caption(false, "hibernate") == "秒后进入休眠", "立即态说明带动作名");
  CHECK(m::badge(false, false).empty(), "本机动作不显示来源徽章");
  CHECK(m::badge(false, true) == "来自远程指令", "远程动作显示来源徽章");
  CHECK(m::badge(true, false).empty(), "计划提醒（本机计划）不显示远程徽章");
}

// 计划提醒态：两个按钮（取消计划 / 知道了），标题与说明说明「自动执行」。
void test_remind_state() {
  const m::Card c = m::layout(/*remind=*/true);
  CHECK(c.has_secondary, "提醒态有次按钮");
  CHECK(c.secondary.w > 0.0f, "提醒态次按钮有实际宽度");
  CHECK(c.primary.x + c.primary.w <= c.secondary.x, "主次按钮不重叠（主在左）");
  CHECK(std::string(m::primary_label(true)) == "取消计划", "提醒态主按钮是「取消计划」");
  CHECK(std::string(m::secondary_label(true)) == "知道了", "提醒态次按钮是「知道了」");
  CHECK(m::title(true, "hibernate") == "计划即将自动执行", "提醒态标题与动作无关");
  CHECK(m::caption(true, "hibernate") == "秒后自动休眠", "提醒态说明带动作名");
  CHECK(m::caption(true, "sleep") == "秒后自动睡眠", "提醒态说明区分睡眠");
  CHECK(m::subtitle(true, "明早唤醒") == "明早唤醒", "提醒态展示计划名");
  CHECK(m::subtitle(false, "明早唤醒").empty(), "立即动作态不展示计划名");
  CHECK(std::string(m::secondary_label(false)).empty(), "立即动作态次按钮无文案");
}

// 卡片内所有矩形都要落在卡片范围里（文案/按钮画到卡片外是离屏看不出来的错位）。
void test_boxes_inside_card() {
  for (int remind = 0; remind <= 1; ++remind) {
    const m::Card c = m::layout(remind != 0);
    const m::Box boxes[] = {c.title, c.subtitle, c.seconds, c.caption,
                            c.progress, c.hint, c.primary, c.secondary};
    bool inside = true;
    for (const auto& b : boxes) {
      if (b.w <= 0.0f && b.h <= 0.0f) continue;  // 未使用的槽位
      if (b.x < 0.0f || b.y < 0.0f || b.x + b.w > c.width || b.y + b.h > c.height) {
        inside = false;
      }
    }
    CHECK(inside, remind ? "提醒态各元素都在卡片内" : "立即态各元素都在卡片内");
  }
}

// 进度比例：剩余越少条越短，且必须钳制在 [0,1]（负数宽度的矩形会让 GDI+ 画出诡异图形）。
void test_progress() {
  CHECK(m::progress(10000, 10000) == 1.0f, "刚开始进度满格");
  CHECK(m::progress(5000, 10000) == 0.5f, "中途一半");
  CHECK(m::progress(0, 10000) == 0.0f, "到点进度为 0");
  CHECK(m::progress(-100, 10000) == 0.0f, "过期为 0（不出现负宽度）");
  CHECK(m::progress(20000, 10000) == 1.0f, "超出总量钳到 1");
  CHECK(m::progress(1000, 0) == 0.0f, "总量为 0 不除零");
}

// 落点：水平居中、竖直在工作区上方 1/3；负坐标与极小工作区都要钳制在可见范围。
void test_position() {
  int x = 0, y = 0;
  // 主屏 1920x1080，工作区从 (0,0) 起
  m::position(0, 0, 1920, 1040, 420, 208, &x, &y);
  CHECK(x == (1920 - 420) / 2, "水平居中");
  CHECK(y > 0 && y < 1040 / 2, "竖直位于工作区上方（不压住屏幕中心）");
  CHECK(y + 208 <= 1040, "不超出工作区底部");

  // 副屏在主屏左侧：工作区坐标为负
  m::position(-1920, 0, 1920, 1040, 420, 208, &x, &y);
  CHECK(x >= -1920, "负坐标工作区不向左越界");
  CHECK(x + 420 <= -1920 + 1920, "负坐标工作区不向右越界");

  // 小屏：卡片比工作区还大 -> 落到工作区左上角，不出现半张卡片在屏幕外
  m::position(0, 0, 300, 150, 420, 208, &x, &y);
  CHECK(x == 0 && y == 0, "小屏退化为工作区左上角");

  // 工作区下移（任务栏在顶部）
  m::position(100, 40, 1920, 1000, 420, 208, &x, &y);
  CHECK(x >= 100 && y >= 40, "工作区偏移时落点跟随");
  CHECK(x + 420 <= 2020 && y + 208 <= 1040, "工作区偏移时不越界");
}

}  // namespace

int main() {
  test_countdown_state();
  test_remind_state();
  test_boxes_inside_card();
  test_progress();
  test_position();
  if (g_fail == 0) {
    std::printf("\n全部浮层几何/文案测试通过\n");
    return 0;
  }
  std::printf("\n%d 项浮层几何/文案测试失败\n", g_fail);
  return 1;
}
