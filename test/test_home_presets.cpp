// 单元测试：主页快捷预设（gui/home_presets.h）与命令号段。
//
// 防的症状：按钮上写「3h」但命令按 180 分钟以外算、快捷唤醒的「明早 9 点」写成了相对
// 小时——用户点下去才知道错，且错的是数值不是崩溃，肉眼截图完全看不出来。
#include <cstdio>
#include <string>
#include <vector>

#include "gui/home_status.h"
#include "gui/home_presets.h"
#include "gui/ui_ids.h"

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

namespace hp = gui::home_presets;
using namespace gui;

void test_presets() {
  CHECK(hp::kPresetCount == 6, "每组快捷预设 6 个");
  const char* wake_labels[] = {"8h", "12h", "16h", "明早8点", "明早9点", "明早10点"};
  const char* minute_labels[] = {"5min", "15min", "30min", "1h", "2h", "3h"};
  const int minutes[] = {5, 15, 30, 60, 120, 180};
  for (int i = 0; i < hp::kPresetCount; ++i) {
    CHECK(std::string(hp::kWakeLabels[i]) == wake_labels[i], "快捷唤醒文案与序号一致");
    CHECK(std::string(hp::kMinuteLabels[i]) == minute_labels[i], "快捷休眠 / 保持清醒文案一致");
    CHECK(hp::kMinutes[i] == minutes[i], "分钟档位与文案一致");
    CHECK((hp::kWakeHours[i] > 0) != (hp::kWakeAtHour[i] > 0),
          "快捷唤醒每格恰好一种是相对小时 / 定点小时");
  }
  CHECK(hp::kWakeHours[0] == 8 && hp::kWakeHours[1] == 12 && hp::kWakeHours[2] == 16,
        "前三格是 8h / 12h / 16h");
  CHECK(hp::kWakeAtHour[3] == 8 && hp::kWakeAtHour[4] == 9 && hp::kWakeAtHour[5] == 10,
        "后三格是明早 8 / 9 / 10 点");
}

void test_command_ids() {
  for (int i = 0; i < hp::kPresetCount; ++i) {
    CHECK(is_home_preset_command(static_cast<int>(home_wake_preset_cmd(i))), "快捷唤醒命令归主页预设段");
    CHECK(is_home_preset_command(static_cast<int>(home_hib_preset_cmd(i))), "快捷休眠命令归主页预设段");
    CHECK(is_home_preset_command(static_cast<int>(home_keep_preset_cmd(i))), "保持清醒命令归主页预设段");
  }
  CHECK(!is_home_preset_command(static_cast<int>(home_wake_preset_cmd(hp::kPresetCount))),
        "预设段末尾不外溢");
  CHECK(!is_settings_command(static_cast<int>(home_wake_preset_cmd(0))) &&
            !is_display_command(static_cast<int>(home_wake_preset_cmd(0))),
        "主页预设命令不被别的页面谓词抢走");
  CHECK(is_home_command(CMD_HOME_HIB_DISARM) && is_home_command(CMD_HOME_KEEP_DISARM),
        "撤销休眠 / 撤销保持作息命令都归主页派发");
  CHECK(is_home_command(CMD_HOME_NOW_HIB) && is_home_command(home_hib_preset_cmd(0)),
        "主页的立即休眠与预设命令仍归主页派发");
  CHECK(!is_home_command(CMD_NAV_HOME) && !is_home_command(CMD_DLG_CONFIRM),
        "主页命令谓词不误收导航或对话框命令");
  CHECK(!is_settings_command(CMD_HOME_HIB_DISARM) && !is_wake_command(CMD_HOME_HIB_DISARM) &&
            !is_settings_command(CMD_HOME_KEEP_DISARM) && !is_wake_command(CMD_HOME_KEEP_DISARM),
        "撤销按钮不会落到设置页 / 唤醒页处理器");
}

void test_home_status() {
  const int64_t now = 1000000;
  using gui::home_status::Pending;
  CHECK(gui::home_status::hibernate_status_text(Pending{}) == "未计划", "没有休眠计划时显示未计划");

  std::vector<scheduler::ScheduleOut> snap;
  auto add = [&](const char* action, const char* status, int64_t due) {
    scheduler::ScheduleOut s;
    s.action = action;
    s.status = status;
    s.due_at_ms = due;
    snap.push_back(s);
  };
  add("hibernate", "scheduled", now + 1200000);
  add("hibernate", "scheduled", now + 300000);
  add("hibernate", "fired", now + 1000);
  add("hibernate", "cancelled", now + 2000);
  add("sleep", "scheduled", now + 60000);
  add("wake", "armed", now + 90000);

  const Pending p = gui::home_status::pending_hibernate(snap, now);
  CHECK(p.count == 2, "只统计未执行的休眠计划，不算睡眠 / 唤醒 / 已执行 / 已取消");
  CHECK(p.remaining_sec == 300, "倒计时取最早到期的休眠计划（向上取整为整秒）");
  CHECK(gui::home_status::hibernate_status_text(p) == "已计划 2 条 · 剩余 00:05:00",
        "状态文案含条数与 HH:MM:SS 倒计时");

  const Pending one = gui::home_status::pending_hibernate(snap, now + 1200000 - 65000);
  CHECK(one.count == 2 && one.remaining_sec == 0, "计划到点但还没被调度器消费时仍可撤销");

  std::vector<scheduler::ScheduleOut> single;
  scheduler::ScheduleOut due_now;
  due_now.action = "hibernate";
  due_now.status = "scheduled";
  due_now.due_at_ms = now + 1;
  single.push_back(due_now);
  const Pending one_plan = gui::home_status::pending_hibernate(single, now);
  CHECK(one_plan.count == 1 && one_plan.remaining_sec == 1, "剩一毫秒也向上取整为 1 秒");
  CHECK(gui::home_status::hibernate_status_text(one_plan) == "已计划 1 条 · 剩余 00:00:01",
        "单条计划也显示条数与倒计时");
  CHECK(gui::home_status::hibernate_status_text(Pending{1, 65}) == "已计划 1 条 · 剩余 00:01:05",
        "分秒进位按整秒展示");
}

}  // namespace

int main() {
  test_presets();
  test_command_ids();
  test_home_status();
  if (g_fail != 0) {
    std::printf("%d check(s) failed\n", g_fail);
    return 1;
  }
  std::printf("all home preset checks passed\n");
  return 0;
}
