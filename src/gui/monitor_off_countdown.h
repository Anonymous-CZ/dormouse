// 息屏 3 秒倒计时的判定纯逻辑（不 include <windows.h>，可由 test_monitor_off_countdown
// 独立链接回归）。
//
// 为什么单独成头：「倒计时期间用户一动鼠标/敲键就取消」这条契约里藏着两个必须钉死的坑 ——
//  1) 起倒计时的**那次点击本身就是一次输入**。若起倒计时后立刻比较输入时间戳，
//     下一拍（200ms 心跳）就会判成「用户操作了」而自我取消，功能永远不生效；
//  2) 判断必须用 32 位 tick 的**不等比较**而不是大小比较：GetTickCount 会在 49.7 天回绕。
// 两者都是「在这台机器上跑一次就看起来正常、换台机器/换时机就失效」的错误，只能靠断言兜住。
#pragma once

#include <cstdint>

namespace gui {
namespace monitor_off_countdown {

// 反悔窗口长度。3 秒是「来得及挪开手」与「不觉得点了没反应」的折中。
inline constexpr int64_t kCountdownMs = 3000;

// 一次心跳（WM_TIMER，200ms 一拍）的判定结果。
enum class Tick {
  Idle,               // 没有在途倒计时
  EstablishBaseline,  // 第一拍：只记录当前输入时间戳作为基线，不做任何判定
  Wait,               // 倒计时进行中，尚无输入
  Cancel,             // 基线之后检测到新的键鼠输入 → 取消息屏
  Fire,               // 倒计时到期 → 真正息屏
};

// 判定一次心跳。
//   pending       是否处于倒计时态
//   now_ms        当前墙钟毫秒（与 deadline_ms 同源）
//   deadline_ms   到期时刻（begin 时算好）
//   have_baseline 是否已建立输入基线（false = 这是 start 之后的第一拍）
//   baseline_tick 基线输入时间戳（GetLastInputInfo 的 dwTime）
//   current_tick  本拍读到的输入时间戳
//
// 取消优先于到期：两者落在同一拍时说明输入发生在到期之前的某个时刻，而「用户还在操作」
// 是更强的信号 —— 宁可让屏幕多亮一拍，也不能在用户眼皮底下把屏幕关掉。
inline Tick evaluate(bool pending, int64_t now_ms, int64_t deadline_ms, bool have_baseline,
                     unsigned baseline_tick, unsigned current_tick) {
  if (!pending) return Tick::Idle;
  if (!have_baseline) return Tick::EstablishBaseline;
  // 用 != 比较 32 位 tick：回绕（49.7 天）后数值会变小，用 > 会漏判
  if (current_tick != baseline_tick) return Tick::Cancel;
  if (now_ms >= deadline_ms) return Tick::Fire;
  return Tick::Wait;
}

}  // namespace monitor_off_countdown
}  // namespace gui
