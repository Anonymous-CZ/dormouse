// 鍥炬爣搴擄細SVG path `d` 甯搁噺锛?0脳20 viewBox锛屼笌 Rust 鐗?icons.rs 鍚屾簮锛? 鏋佸皬瑙ｆ瀽鍣ㄣ€?
// 闆跺閮ㄨ祫婧愶紱GDI+ 缁樺埗鎶樼嚎锛堟弿杈归鏍硷級銆?
#pragma once

#include <string>
#include <vector>

namespace gui {
namespace icons {

// path 甯搁噺锛堜笌 ../src/icons.rs 閫愬瓧鑺備竴鑷达級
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
extern const char* TRASH;
extern const char* TIMER;

// 音量（喇叭 + 两道声波）。C++ 侧新增：与 tools/icons.generated.txt / Rust 的
// icons.rs 同步表暂未收录（那套表按整表计数校验），因此本地手写，只使用解析器
// 支持的 M/L/H/V/A/Z 指令（无 C/S/Q 曲线，写了会被解析器丢弃导致图标断裂）。
extern const char* VOLUME;

// 活动曲线（性能监控页）。与 VOLUME 同款：C++ 侧本地手写、只使用解析器支持的
// M/L/H/V/A/Z 指令（lucide 原版 activity 的曲线段会被解析器丢弃导致图标断裂）。
extern const char* METRICS;

// 截图（3.23.0）：裁剪框四角 + 中心取景十字。与 VOLUME / METRICS 同款本地手写，
// 只使用解析器支持的 M/L/H/V/A/Z 指令（lucide 原版 "scan"/"crop" 带曲线段会被丢弃）。
extern const char* SCREENSHOT;

// 设置（齿轮）哨兵：外圈是 8 段虚线圆，path 子集里没有 dash，无法用 path 表达，
// 因此不是一段 path 数据，而是交给绘制层特判（见 widgets.cpp 的 draw_icon）。
// 与 Rust 版 icons.rs 的 SETTINGS_SPECIAL 同值。
extern const char* SETTINGS_SPECIAL;

// 瑙ｆ瀽 path 寰楀埌鎶樼嚎缁勶紙20脳20 鍧愭爣绯伙級銆?
std::vector<std::vector<std::pair<float, float>>> parse(const std::string& d);

}  // namespace icons
}  // namespace gui
