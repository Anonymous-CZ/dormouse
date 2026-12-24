// 单元测试：设置页命令归属（gui/ui_ids.h 的 is_settings_command）。
//
// 防的症状：设置页「远程能力」五行开关悬停有高亮、点击完全没反应。
// 命中表不看分派谓词，所以 hover 正常；dispatch_command 曾经用闭区间
// CMD_SET_AUTOSTART(50) .. CMD_SET_CHECK_UPDATE(62)，而能力开关是 63–67，
// 落在对话框命令(70) 之前的空档里，点击被计划中心兜底吃掉。
// 离屏截图看不出「点了没切换」，只能在这里钉死：谓词认它们，旧区间不认。
#include <cstdio>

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

using namespace gui;

bool claimed_elsewhere(int id) {
  return is_nav_command(id) || is_wake_command(id) || is_display_command(id) ||
         is_metrics_command(id) || is_hotkey_command(id) || is_input_lock_command(id) ||
         is_screenshot_page_command(id) || is_program_row_cmd(id) || is_plan_program_cmd(id);
}

// 旧分派写的就是这个闭区间。能力开关必须同时满足「旧区间为假、新谓词为真」，
// 否则有人把上界改回去，点击会再次静默失效。
bool old_settings_range(int id) {
  return id >= CMD_SET_AUTOSTART && id <= CMD_SET_CHECK_UPDATE;
}

void test_remote_caps_escape_old_range() {
  const Cmd caps[] = {CMD_SET_REMOTE_CAP_0, CMD_SET_REMOTE_CAP_1, CMD_SET_REMOTE_CAP_2,
                      CMD_SET_REMOTE_CAP_3, CMD_SET_REMOTE_CAP_4};
  for (Cmd cap : caps) {
    const int id = static_cast<int>(cap);
    CHECK(is_settings_command(id), "远程能力开关归设置页");
    CHECK(!old_settings_range(id), "远程能力开关不在旧闭区间 50..62 内");
    CHECK(id > static_cast<int>(CMD_SET_CHECK_UPDATE) && id < static_cast<int>(CMD_DLG_CONFIRM),
          "远程能力开关落在 62 与对话框 70 之间的空档");
    CHECK(!claimed_elsewhere(id), "远程能力开关不被其它页面的谓词抢走");
  }
}

void test_existing_settings_still_routed() {
  // 从闭区间改成逐条列举时，漏掉任何一条旧命令都会变成「开机自启 / 检查更新点了没反应」。
  const Cmd kept[] = {
      CMD_SET_AUTOSTART,     CMD_SET_TRAY_MIN,           CMD_SET_REMIND,
      CMD_SET_THEME_LIGHT,   CMD_SET_THEME_DARK,         CMD_SET_THEME_SYS,
      CMD_SET_REMIND_LEAD,   CMD_SET_PAIR_DEVICE,        CMD_SET_DISABLE_REMOTE,
      CMD_SET_HISTORY_TOGGLE, CMD_SET_POLL_INTERVAL,     CMD_SET_OPEN_PROGRAM_CONFIG,
      CMD_SET_CHECK_UPDATE,
  };
  for (Cmd cmd : kept) {
    const int id = static_cast<int>(cmd);
    CHECK(is_settings_command(id), "原设置命令仍归设置页");
    CHECK(old_settings_range(id), "原设置命令仍在 50..62");
  }
}

void test_metrics_page_switch_routed() {
  // 新增的「性能监控页」开关在设置页常规区：谓词要认它，否则点击落到兜底（无反应）。
  const int id = static_cast<int>(CMD_SET_METRICS_PAGE);
  CHECK(is_settings_command(id), "性能监控页开关归设置页");
  CHECK(!old_settings_range(id), "性能监控页开关不在旧闭区间 50..62 内");
  CHECK(!claimed_elsewhere(id), "性能监控页开关不被其它页面的谓词抢走");
}

void test_other_pages_not_swallowed() {
  // 设置分支在 dispatch 里排在热键 / 键鼠锁定之前。谓词若把它们认进来，
  // 会进 on_settings_command 的 default，同样是「点了没反应」。
  CHECK(!is_settings_command(static_cast<int>(kHotkeyToggleCmd)), "热键总开关不归设置谓词");
  CHECK(!is_settings_command(static_cast<int>(input_lock_cmd(kInputLockSlotMouse))),
        "键鼠锁定开关不归设置谓词");
  CHECK(!is_settings_command(CMD_DLG_CONFIRM), "对话框确认不归设置谓词");
  CHECK(!is_settings_command(CMD_PROGRAM_NEW), "软件页命令不归设置谓词");
  CHECK(!is_settings_command(CMD_NAV_SETTINGS), "切到设置页不是设置命令");
  CHECK(!is_settings_command(CMD_NONE), "空命中不是设置命令");
}

}  // namespace

int main() {
  test_remote_caps_escape_old_range();
  test_existing_settings_still_routed();
  test_metrics_page_switch_routed();
  test_other_pages_not_swallowed();
  if (g_fail == 0) {
    std::printf("全部通过\n");
  } else {
    std::printf("%d 项失败\n", g_fail);
  }
  return g_fail != 0;
}
