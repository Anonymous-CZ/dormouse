// 闲置检测的 UI 线程驱动（3.19.0）。
//
// 为什么单独成模块而不是塞进 commands.cpp：commands.cpp 已经 90KB+ 且只做「用户点了什么」，
// 本模块是「时间到了做什么」—— 它有自己的每拍状态机（探测节流 / 结论落地 / 倒计时 / 恢复），
// 与命令层共用的是「执行动作」那几个入口（息屏复用 commands 的 3 秒反悔窗口）。
//
// 线程约定：**全部函数只在 UI 线程调用**（tick 来自 window.cpp 的 kTimerUI 心跳，
// on_probe_result 来自 handle_display_result 的消息处理，其余来自命令分发）。
#pragma once

#include <cstdint>
#include <string>

#include "gui/idle_watch_math.h"
#include "gui/ui_state.h"

namespace gui::idle_watch {

// 每拍推进：取键鼠空闲时长 → 需要时入队一次活动探测 → 结论为「无活动」才执行动作；
// 用户回来（空闲未到阈值）则恢复亮度并清运行态。复用主窗口 kTimerUI 心跳，不新开定时器。
void tick(UiState& st);

// 探测结果落地（window.cpp 的 handle_display_result 调用）。
void on_probe_result(UiState& st, bool active, const std::string& reason, bool skip,
                     bool powercfg_available);

// 亚秒内容：息屏 / 锁屏倒计时在途，或「已取消…」提示窗口内。
// window.cpp 据此把心跳留在 200ms 档（否则取消检测精度退化到最长 1 秒）。
bool has_subsecond_content(const UiState& st);

// 提示是否处于展示窗口内（状态行的倒计时 / 取消提示）。供「提示消失那一拍补一次重绘」
// 的既有范式使用（显示页不是秒级动态页，少了这一帧文案会留在界面上）。
bool hint_active(const UiState& st, int64_t now_ms);

// 卡片状态行文案（页面直接画它，判定与格式在 idle_watch_math::status_text 里）。
std::string status_line(const UiState& st, int64_t now_ms);

// ── 配置入口（命令层调用）──
// 切换动作：写生效值 + 落盘 + 复位运行态（旧的基线 / 倒计时属于旧动作）。
void set_action(UiState& st, idle_watch_math::Action action);
// 应用输入框里的分钟数 / 目标百分比。解析失败时 Toast 报错并返回 false（不改生效值）。
bool apply_minutes(UiState& st);
bool apply_dim_percent(UiState& st);

// 取消锁屏倒计时（by_input=true 时显示「已取消锁屏」提示）。
void cancel_countdown(UiState& st, bool by_input);

}  // namespace gui::idle_watch
