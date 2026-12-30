// 软件内部图标：全部来自开源图标库 Lucide 的 24×24 矢量路径（lucide-static 1.94.0）。
//
// 这里只保留调用方使用的语义化名字（icons::HOME 等）；真正的 path 数据在
// gui/lucide_icons.h，解析由 gui/svg_path.cpp 负责（支持 SVG 的 C/S/Q/T/A 等
// 完整 path 语法）。图形来源与许可见 third_party/lucide/LICENSE 与 THIRD_PARTY_NOTICES.md。
#pragma once

#include <string>
#include <utility>
#include <vector>

namespace gui {
namespace icons {

extern const char* HOME;
extern const char* PLANS;
extern const char* WAKE;
extern const char* POWER;
extern const char* MOON;
extern const char* SUN;
extern const char* PLUS;
extern const char* CLOSE;
extern const char* CHECK;
extern const char* INFO;
extern const char* WARNING;
extern const char* ICON_ERROR;  // ERROR 与 Windows 宏冲突，改名
extern const char* CLOCK;
extern const char* SNOOZE;
extern const char* MENU;
extern const char* CHEVRON;
extern const char* DOWN;
extern const char* COPY;
extern const char* SHIELD;
extern const char* APP;
extern const char* TRASH;
extern const char* TIMER;
extern const char* VOLUME;
extern const char* METRICS;
extern const char* SCREENSHOT;
extern const char* SETTINGS;
extern const char* KEYBOARD;  // 键盘页导航图标
extern const char* MONITOR_COG;   // 屏幕页导航：显示器 + 齿轮
extern const char* SUN_DIM;       // 屏幕亮度
extern const char* SUNRISE;       // 定时亮度
extern const char* SUNSET;        // 息屏
extern const char* CHEVRON_RIGHT; // 展开/进入（右向箭头）

// 把 Lucide path 数据解析成折线组（24×24 viewBox 坐标）。转调 gui/svg_path.cpp。
std::vector<std::vector<std::pair<float, float>>> parse(const std::string& d);

}  // namespace icons
}  // namespace gui
