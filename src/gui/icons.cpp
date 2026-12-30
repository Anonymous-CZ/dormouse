// 软件内部图标的语义名 → Lucide 矢量路径（3.36.x 起全部改用 Lucide）。
//
// 实际 path 数据在 gui/lucide_icons.h（lucide-static 1.94.0，24×24 viewBox），
// 解析转调 gui/svg_path.cpp。这里只做旧名字的别名，调用方无需改动。
#include "gui/icons.h"

#include "gui/lucide_icons.h"
#include "gui/svg_path.h"

namespace gui {
namespace icons {

const char* HOME = lucide_icons::HOUSE;
const char* PLANS = lucide_icons::FOLDER;
const char* WAKE = lucide_icons::ALARM_CLOCK;
const char* POWER = lucide_icons::POWER;
const char* MOON = lucide_icons::MOON;
const char* SUN = lucide_icons::SUN;
const char* PLUS = lucide_icons::PLUS;
const char* CLOSE = lucide_icons::X;
const char* CHECK = lucide_icons::CHECK;
const char* INFO = lucide_icons::INFO;
const char* WARNING = lucide_icons::TRIANGLE_ALERT;
const char* ICON_ERROR = lucide_icons::CIRCLE_ALERT;
const char* CLOCK = lucide_icons::CLOCK;
const char* SNOOZE = lucide_icons::ALARM_CLOCK_CHECK;
const char* MENU = lucide_icons::MENU;
const char* CHEVRON = lucide_icons::CHEVRON_RIGHT;
const char* DOWN = lucide_icons::CHEVRON_DOWN;
const char* COPY = lucide_icons::COPY;
const char* SHIELD = lucide_icons::SHIELD;
const char* APP = lucide_icons::APP_WINDOW;
const char* TRASH = lucide_icons::TRASH_2;
const char* TIMER = lucide_icons::TIMER;
const char* VOLUME = lucide_icons::VOLUME_2;
const char* METRICS = lucide_icons::ACTIVITY;
const char* SCREENSHOT = lucide_icons::SCAN;
const char* SETTINGS = lucide_icons::SETTINGS;
const char* KEYBOARD = lucide_icons::KEYBOARD;
const char* MONITOR_COG = lucide_icons::MONITOR_COG;
const char* SUN_DIM = lucide_icons::SUN_DIM;
const char* SUNRISE = lucide_icons::SUNRISE;
const char* SUNSET = lucide_icons::SUNSET;
const char* CHEVRON_RIGHT = lucide_icons::CHEVRON_RIGHT;

// 这些指针必须保持「常量初始化」：page_nav 的 kNavItems 是静态表，静态初始化阶段就
// 拷贝这些指针；若改成运行期赋值（例如从另一个 TU 的普通 extern 变量复制），跨 TU
// 初始化顺序会让静态表里的指针全为 nullptr —— 侧栏整排图标消失（3.36.x 踩过）。
// lucide_icons 里的路径常量因此是 inline constexpr（见 lucide_icons.h）。

std::vector<std::vector<std::pair<float, float>>> parse(const std::string& d) {
  return svg_path::parse(d);
}

}  // namespace icons
}  // namespace gui
