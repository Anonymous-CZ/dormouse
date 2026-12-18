// 单元测试：主页快捷预设（gui/home_presets.h）与命令号段。
//
// 防的症状：按钮上写「3h」但命令按 180 分钟以外算、快捷唤醒的「明早 9 点」写成了相对
// 小时——用户点下去才知道错，且错的是数值不是崩溃，肉眼截图完全看不出来。
#include <cstdio>
#include <string>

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
}

}  // namespace

int main() {
  test_presets();
  test_command_ids();
  if (g_fail != 0) {
    std::printf("%d check(s) failed\n", g_fail);
    return 1;
  }
  std::printf("all home preset checks passed\n");
  return 0;
}
