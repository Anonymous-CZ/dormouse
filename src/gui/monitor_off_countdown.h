// 息屏按钮的 3 秒恢复窗口纯逻辑（不 include <windows.h>，可由单测独立链接）。
// 第一次点击立即息屏，只有 3 秒内再次点击同一个按钮才点亮显示器。鼠标移动和键盘输入
// 不参与状态机，避免显示器已经按用户意图关闭后又被无意输入取消。
#pragma once

#include <cstdint>

namespace gui {
namespace monitor_off_countdown {

// 同一按钮恢复窗口长度。
inline constexpr int64_t kCountdownMs = 3000;

// 一次心跳（WM_TIMER，200ms 一拍）的判定结果。
enum class Tick {
  Idle,               // 没有在途倒计时
  Wait,               // 3 秒恢复窗口进行中
  Expire,             // 3 秒恢复窗口结束
};

inline Tick evaluate(bool pending, int64_t now_ms, int64_t deadline_ms) {
  if (!pending) return Tick::Idle;
  return now_ms >= deadline_ms ? Tick::Expire : Tick::Wait;
}

enum class ClickAction {
  None,
  TurnOff,
  TurnOn,
};

// 返回这次点击的系统动作。窗口到期后先回到普通息屏按钮，再点击仍是一次新的息屏请求。
inline ClickAction click(bool pending, int64_t now_ms, int64_t deadline_ms) {
  if (!pending || now_ms >= deadline_ms) return ClickAction::TurnOff;
  return ClickAction::TurnOn;
}

}  // namespace monitor_off_countdown
}  // namespace gui
