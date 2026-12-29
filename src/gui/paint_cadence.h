// 主窗口重绘节拍决策纯逻辑（不 include <windows.h>，可由 test_paint_cadence
// 独立链接回归）。
//
// 为什么单独成头：把「逻辑心跳」「重绘节拍」「表头重绘」三件事解耦并按窗口关注度分档后，
// 藏着几条只能靠断言钉死的契约 ——
//  1) 亚秒内容（息屏 3 秒反悔窗口 / Grace 倒计时对话框 / Toast / 升级进度）的优先级
//     高于一切降频：心跳一旦在反悔窗口期间降到 1s，键鼠取消检测就退化成「最多晚 1 秒」，
//     用户会看到点了息屏却还能凭空复活；
//  2) 不可见（隐藏到托盘 / 最小化）时内容再动态也不能重绘 —— InvalidateRect 对隐藏
//     窗口只是一次无用的脏标记，GDI+ 整窗重绘更是纯浪费；但**到期判定仍要靠心跳驱动**，
//     所以心跳不能停，只能降档（到期动作由 power_countdown::evaluate 的迟到补偿兜底）；
//  3) 前台的纯秒级页（主页 / 计划 / 唤醒设置）动态内容全部是秒级数字，5Hz 全窗 GDI+
//     重绘换成「跨秒才重绘」后视觉零差异，CPU 却降到约 1/5；
//  4) **表头重绘走独立定时器**（3.12.3）：声音锁的三频段实时条需要一个比逻辑心跳更密的
//     重绘节拍，但它**绝不能**把逻辑心跳一起提上来 —— 实测整窗 GDI+ 重绘约 8ms/帧
//     （960×680@100%，200% 缩放下约 18ms），而逻辑心跳每拍还要跑远程指令消费、调度事件、
//     到期判定、落盘防抖等一堆与表头无关的活，一起提到 20Hz 等于白花四倍。
// 调用方（window.cpp）必须保证：decide() 的两个周期都只在**与当前不同**时才 SetTimer /
// KillTimer（SetTimer 会重置计时，每拍调用会让节拍漂移）；repaint 为 true 时才 invalidate。
#pragma once

#include <cstdint>
#include <string>

namespace gui {
namespace paint_cadence {

// 只复用结构完全相同的主页。计时数字可以原地刷新，撤销按钮、侧栏角标、
// 警告条和命中区域有任何改变都必须回到整帧路径。
struct HomeFrame {
  int width = 0, height = 0;
  unsigned dpi = 0;
  uint64_t revision = 0;
  int program_count = 0;
  bool warning = false;
  bool hibernate_allowed = false;
  bool keeping = false;
  int keep_minutes = 0;
  std::string remote_status;
  bool operator==(const HomeFrame&) const = default;
};

constexpr bool can_refresh_home(const HomeFrame& previous, const HomeFrame& next, bool overlay) {
  return !overlay && previous == next;
}

constexpr bool show_main_meter(bool volume_page, bool enabled) {
  return volume_page && enabled;
}

// 逻辑心跳的两档周期（与表头重绘无关）。
// 活跃档 200ms：前台窗口的常驻节拍（悬浮提示 450ms 延时手感依赖这个节拍），
//              以及一切亚秒内容存在期间（含后台/隐藏 —— 见契约 1）。
// 空闲档 1000ms：后台可见（失焦 / 被其他窗口挡住）时。秒级倒计时仍每秒跳动，
//              到期动作最坏延后 1s（evaluate 的迟到补偿保证仍会执行）。
inline constexpr unsigned kActiveIntervalMs = 200;
inline constexpr unsigned kIdleIntervalMs = 1000;

// 表头（声音锁三频段实时条）**独立**的重绘周期；0 = 关掉表头定时器（没人在画表时不占节拍）。
// 为什么是 100ms 而不是更密：电平包络本身是 60ms 攻击 / 250ms 释放，采样再密也看不出差别，
// 10Hz 在观感上已经「实时」；而按上文的实测，20Hz 要多付一倍 CPU（~16% 单核）。
inline constexpr unsigned kMeterForegroundIntervalMs = 100;
// 表头所在的主窗口失焦/被挡住时：降到 2Hz —— 没人盯着看，但也不是完全冻住。
inline constexpr unsigned kMeterBackgroundIntervalMs = 500;

// 窗口关注度三态。
enum class Visibility {
  Foreground,  // 可见且是当前前台窗口
  Background,  // 可见但不是前台窗口（失焦 / 被其他窗口挡住）
  Hidden,      // 不可见（隐藏到托盘）或最小化（最小化窗口 IsVisible 仍为真）
};

// 一次心跳的输入。
struct Inputs {
  Visibility visibility;
  bool subsecond_content;      // 亚秒内容：对话框 / Toast / 息屏反悔窗口 / 升级进度
  bool second_ticker;          // 秒级动态页：主页 / 计划 / 唤醒设置（无亚秒动画）
  bool second_bucket_elapsed;  // 距上次秒级重绘已跨过 1s 秒桶（now_ms/1000 变化）
  // 声音锁表头（分频段实时幅度条）画在哪儿：
  bool meter_in_main;   // 主窗口正在画（当前页是「音量」且声音锁开着）
  bool meter_in_panel;  // 托盘快捷面板正在画（面板可见且声音锁开着）
};

// 一次心跳的输出。
struct Decision {
  unsigned timer_interval_ms;  // 逻辑心跳应收到的周期（kActiveIntervalMs / kIdleIntervalMs）
  bool repaint;                // 本拍是否值得 runtime::invalidate()
  unsigned meter_interval_ms;  // 表头定时器应收到的周期；0 = 关掉（不显示表头时）
  bool meter_repaint_main;     // 表头重绘的那一拍是否要重画主窗口（false = 只有面板在画表头）
};

inline Decision decide(const Inputs& in) {
  Decision d{};

  // ── 表头定时器（与逻辑心跳完全独立）──
  // 「主窗口真的在画表头」= 它在画 **且** 不是隐藏/最小化状态；隐藏时表头没人看，
  // 一律关掉（音频采集与压制由音频线程独立完成，与这个 UI 节拍无关）。
  const bool main_shows_meter = in.meter_in_main && in.visibility != Visibility::Hidden;
  if (in.meter_in_panel) {
    // 面板是刚右键点出来的瞬态浮层：此刻用户一定在看它，而且面板窗口很小
    // （约 340×430），10Hz 整窗重绘的成本可以忽略，不必跟着主窗口的关注度降档。
    d.meter_interval_ms = kMeterForegroundIntervalMs;
  } else if (main_shows_meter) {
    d.meter_interval_ms = in.visibility == Visibility::Foreground ? kMeterForegroundIntervalMs
                                                                  : kMeterBackgroundIntervalMs;
  }
  d.meter_repaint_main = main_shows_meter;

  // ── 逻辑心跳 ──
  // 不可见：重绘是纯浪费，一律 false；心跳保留（到期判定不能停），仅亚秒内容
  // 在途时维持活跃档，保证反悔窗口检测与 Grace 到期不受窗口可见性影响。
  if (in.visibility == Visibility::Hidden) {
    d.timer_interval_ms = in.subsecond_content ? kActiveIntervalMs : kIdleIntervalMs;
    d.repaint = false;
    return d;
  }
  // 亚秒内容优先级最高：无论前台后台，心跳回活跃档且每拍重绘（进度 / 倒计时动画）。
  if (in.subsecond_content) {
    d.timer_interval_ms = kActiveIntervalMs;
    d.repaint = true;
    return d;
  }
  // 纯秒级页只在跨秒的那一拍重绘 —— 数字本来每秒才变一次，5Hz 是白画。
  d.timer_interval_ms =
      in.visibility == Visibility::Foreground ? kActiveIntervalMs : kIdleIntervalMs;
  d.repaint = in.second_ticker && in.second_bucket_elapsed;
  return d;
}

}  // namespace paint_cadence
}  // namespace gui
