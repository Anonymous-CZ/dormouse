// 休眠 / 睡眠 10 秒倒计时的判定纯逻辑（不 include <windows.h>，可由 test_power_countdown
// 独立链接回归）。
//
// 为什么单独成头：本改造把「二次确认弹窗 + 10 秒反悔窗口」两段式收敛为「一次触发 → 10 秒
// 倒计时 → 到期执行」，于是这段倒计时成了破坏性电源动作唯一的缓冲。三个触发点（首页按钮、
// 托盘菜单、远程指令）全部走它，判定写错的表现是「提前断电」或「永不执行」，都属于点一次
// 看不出来的契约，只能靠断言钉死。
#pragma once

#include <cstdint>
#include <string>

namespace gui {
namespace power_countdown {

// 倒计时长度。10 秒是「来得及看清并点取消」与「不像点了没反应」的折中；比息屏的 3 秒长，
// 因为本动作不可逆（未保存的工作会丢失）。
inline constexpr int64_t kCountdownMs = 10000;

// 一次心跳（WM_TIMER，200ms 一拍）的判定结果。
enum class Tick {
  Idle,  // 没有在途倒计时
  Wait,  // 倒计时进行中，尚未到期
  Fire,  // 到期 → 执行电源动作
};

// 判定一次心跳。now_ms >= deadline_ms 才算到期 —— 心跳迟到（机器卡顿 / 刚唤醒）时必须补执行，
// 但多等的那一毫秒也不能提前断电。
//
// 刻意**没有** Cancel：本动作的取消只认倒计时对话框上的「取消」按钮与 Esc（显式意图），不做
// 「任意键鼠输入即取消」（与 gui/monitor_off_countdown.h 的策略有意不同）—— 远程无人值守时
// 鼠标抖动 / 键盘回弹会把一次已经在途的电源动作静默取消掉，那比晚 10 秒更糟。
inline Tick evaluate(bool pending, int64_t now_ms, int64_t deadline_ms) {
  if (!pending) return Tick::Idle;
  return now_ms >= deadline_ms ? Tick::Fire : Tick::Wait;
}

// 剩余秒数（向上取整；未在途或已过期一律 0）。
// 向上取整是契约：刚点开必须显示 10 而不是 9（10000ms 被截成 9 会让人以为倒计时已经在跑）。
inline int remaining_seconds(bool pending, int64_t now_ms, int64_t deadline_ms) {
  if (!pending) return 0;
  const int64_t remain = deadline_ms - now_ms;
  return remain > 0 ? static_cast<int>((remain + 999) / 1000) : 0;
}

// 动作名 → 中文名（"sleep" → "睡眠"，其余一律按休眠处理）。
// 收敛对话框标题、窗口内 Toast、托盘通知三处文案 —— 原先散着三份
// `action == "hibernate" ? "休眠" : "睡眠"` 三元式，改一处漏两处的风险很高。
inline const char* action_label(const std::string& action) {
  return action == "sleep" ? "睡眠" : "休眠";
}

}  // namespace power_countdown
}  // namespace gui
