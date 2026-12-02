// 单元测试：逐屏亮度结果的合并规则（display.h 的 merge_monitor_brightness）
//           与界面百分比换算（display.h 的 brightness_percent）。
// 覆盖点：单屏结果不得缩短全量列表、同 index 整条更新、新 index 追加并保持 index 升序、
//         空 patch 不动原表、整表替换（刷新语义）仍能如实收缩列表、
//         DDC 原始档位 / WMI 百分比两条量纲各自的换算与不支持时返回 -1。
//
// 为什么值得单测：display::set_brightness(单块屏) 只返回被操作的那一块屏，落地层只要
// 退回「整表覆盖」，多屏面板就会少一条亮度行、显示页的多屏选择器塌成单屏 —— 这类缺陷
// 在单屏机器上完全看不出来，只能靠断言钉死。
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

#include "display.h"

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

using display::MonitorBrightness;

// 造一条逐屏记录：index 即枚举顺序（调用方按下标取值的隐含约定）。
MonitorBrightness make(int index, int level, std::string method = "ddc", int max = 100) {
  MonitorBrightness m;
  m.index = index;
  m.name = "显示器 " + std::to_string(index + 1);
  m.level = level;
  m.max = max;
  m.method = std::move(method);
  return m;
}

std::vector<MonitorBrightness> two_screens() { return {make(0, 40), make(1, 70)}; }

int level_at(const std::vector<MonitorBrightness>& list, int index) {
  for (const auto& m : list) {
    if (m.index == index) return m.level;
  }
  return -1000;  // 找不到：用一个不可能的值让断言失败
}

bool sorted_by_index(const std::vector<MonitorBrightness>& list) {
  for (size_t i = 1; i < list.size(); ++i) {
    if (list[i - 1].index >= list[i].index) return false;
  }
  return true;
}

// 缺陷本体：第二块屏的单屏结果合并后，列表不能只剩一块屏。
void test_partial_patch_keeps_all_screens() {
  auto monitors = two_screens();
  display::merge_monitor_brightness(monitors, {make(1, 55)});
  CHECK(monitors.size() == 2, "单屏结果不缩短全量列表");
  CHECK(level_at(monitors, 0) == 40, "未被操作的屏数值保持不变");
  CHECK(level_at(monitors, 1) == 55, "被操作的屏更新为新值");
  CHECK(sorted_by_index(monitors), "合并后仍按 index 升序（下标 == index）");
}

// 整条更新：屏名 / 通道 / 上限也可能随通道切换而变化，不能只改 level。
void test_patch_replaces_whole_entry() {
  auto monitors = two_screens();
  display::merge_monitor_brightness(monitors, {make(0, 88, "wmi", 255)});
  CHECK(monitors.size() == 2, "整条替换不改变屏数");
  for (const auto& m : monitors) {
    if (m.index != 0) continue;
    CHECK(m.level == 88 && m.method == "wmi" && m.max == 255, "命中 index 时整条更新");
  }
}

// 追加：首次读到的屏（此前列表里没有这个 index）要补进来并保持升序。
void test_unknown_index_appended_in_order() {
  std::vector<MonitorBrightness> monitors{make(2, 30)};
  display::merge_monitor_brightness(monitors, {make(0, 10)});
  CHECK(monitors.size() == 2, "新 index 被追加");
  CHECK(sorted_by_index(monitors), "追加后仍按 index 升序");
  CHECK(monitors[0].index == 0 && monitors[1].index == 2, "下标与 index 一致");
  CHECK(level_at(monitors, 2) == 30, "原有屏数值未被影响");
}

// 空列表 + 部分结果：如实补进这一块屏（首次右键尚无数据时的路径）。
void test_empty_base() {
  std::vector<MonitorBrightness> monitors;
  display::merge_monitor_brightness(monitors, {make(1, 20), make(0, 60)});
  CHECK(monitors.size() == 2, "空表也能被部分结果填充");
  CHECK(sorted_by_index(monitors), "部分结果乱序送达也能排好");
}

// 空 patch：不动原表（否则一次空结果会把列表清空）。
void test_empty_patch_is_noop() {
  auto monitors = two_screens();
  display::merge_monitor_brightness(monitors, {});
  CHECK(monitors.size() == 2 && level_at(monitors, 0) == 40 && level_at(monitors, 1) == 70,
        "空结果不修改列表");
}

// 全量真值走的是整表替换（不是合并）：拔屏后列表必须真的收缩，合并会留下幽灵屏。
void test_full_replace_still_shrinks() {
  auto monitors = two_screens();
  std::vector<MonitorBrightness> fresh{make(1, 65)};
  monitors = fresh;  // 落地层对非 partial 结果就是这条路径
  CHECK(monitors.size() == 1 && monitors[0].index == 1, "全量替换如实反映拔屏后的集合");
  CHECK(display::any_brightness_supported(monitors), "替换后支持情况重新计算");
}

// 不支持的屏（method=unsupported / level=-1）合并后仍保持「不支持」语义。
void test_unsupported_entry_kept() {
  auto monitors = two_screens();
  display::merge_monitor_brightness(monitors, {make(1, -1, "unsupported")});
  CHECK(monitors.size() == 2, "不支持同样只更新对应行");
  CHECK(!display::is_brightness_supported(monitors[1]), "不支持的屏不被误判成支持");
  CHECK(display::is_brightness_supported(monitors[0]), "其余屏的支持状态不受影响");
}

// 界面百分比唯一入口：设备值 → 0~100。搞错量纲的表现是「拖到 50% 却显示 128% 且刷新跳变」。
void test_brightness_percent() {
  CHECK(display::brightness_percent(make(0, 45, "ddc", 100)) == 45, "0~100 的 DDC 屏：原样即百分比");
  CHECK(display::brightness_percent(make(0, 128, "ddc", 255)) == 50, "0~255 的 DDC 屏：按 max 换算");
  CHECK(display::brightness_percent(make(0, 0, "ddc", 255)) == 0, "0 档换算成 0%");
  CHECK(display::brightness_percent(make(0, 255, "ddc", 255)) == 100, "满档换算成 100%");
  CHECK(display::brightness_percent(make(0, 75, "wmi", 100)) == 75, "WMI 的 level 本身就是百分比");
  CHECK(display::brightness_percent(make(0, 120, "wmi", 100)) == 100, "WMI 的越界值钳到 100");
  CHECK(display::brightness_percent(make(0, -1, "unsupported")) == -1, "不支持的屏返回 -1");
  CHECK(display::brightness_percent(make(0, -1, "ddc")) == -1, "读不到亮度的屏返回 -1");
  // 上限未上报（max == 0）时退化成 0~100，不能把亮度算出屏幕外。
  CHECK(display::brightness_percent(make(0, 60, "ddc", 0)) == 60, "上限未上报时按 0~100 处理");
}

}  // namespace

int main() {
  test_partial_patch_keeps_all_screens();
  test_patch_replaces_whole_entry();
  test_unknown_index_appended_in_order();
  test_empty_base();
  test_empty_patch_is_noop();
  test_full_replace_still_shrinks();
  test_unsupported_entry_kept();
  test_brightness_percent();
  if (g_fail == 0) {
    std::printf("\n全部逐屏结果合并测试通过\n");
    return 0;
  }
  std::printf("\n%d 项逐屏结果合并测试失败\n", g_fail);
  return 1;
}
