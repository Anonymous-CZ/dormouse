// 内置性能基线采样（阶段 0，默认关闭）。
//
// 只做「最小可复盘集」：主窗口重绘次数 / 单帧绘制耗时 / 文本测量耗时 /
// 页面切换延迟。开启后每秒往 <app_data>\profile.csv 追加一行；关闭时所有入口
// 只多一次分支，不取 QPC、不分配、不写盘。
//
// 开关：
//   · 环境变量 DORMOUSE_PROFILE=1；
//   · 或命令行 --profile（见 main.cpp）。
// 输出路径默认 <app_data>\profile.csv，可用 DORMOUSE_PROFILE_PATH 覆盖（便于自动化/沙盒）。
// 这是内部诊断通道，不进普通用户流程，也不改任何页面行为。
#pragma once

#include <cstdint>

namespace gui::profiler {

bool enabled();
void set_enabled(bool on);

// 页面请求时间戳：由 UiState::set_page() 在页面真正变化时记一次。
// 下一次 frame_end 会用它减去当前 QPC，得到「导航 → 首帧上屏」的切换延迟。
void note_page_request();

// 主窗口心跳调用：即使当前页面没有重绘（隐藏到托盘 / 静态页），也按秒把已累计的
// 帧数与文本测量数落一行，避免基线在“没有 WM_PAINT”的场景里完全没有数据。
void tick();

// frame_begin 在 on_paint 开头调用；disabled 时返回 0。
std::uint64_t frame_begin();
void frame_end(std::uint64_t begin_ticks, int page);

// 文本测量：begin 返回 0 表示未启用，end 直接忽略。
std::uint64_t text_begin();
void text_end(std::uint64_t begin_ticks);

}  // namespace gui::profiler
