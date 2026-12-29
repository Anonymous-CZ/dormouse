// 单元测试：主窗口重绘节拍决策纯逻辑（gui/paint_cadence.h）。
// 覆盖点：隐藏/最小化不重绘、亚秒内容优先级最高（含后台/隐藏时心跳仍回活跃档）、
//         后台可见降空闲档且秒级页跨秒才重绘、前台秒级页跨秒重绘但周期保持活跃档、
//         静态页不重绘、声音锁表头**独立定时器**的档位与开关条件（含「表头不得把逻辑
//         心跳一起提上来」这条省电契约）、各档周期常量。缓存复用不能留下过期按钮和提示。
#include <cstdio>

#include "gui/paint_cadence.h"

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

using gui::paint_cadence::decide;
using gui::paint_cadence::Decision;
using gui::paint_cadence::Inputs;
using gui::paint_cadence::kActiveIntervalMs;
using gui::paint_cadence::kIdleIntervalMs;
using gui::paint_cadence::kMeterBackgroundIntervalMs;
using gui::paint_cadence::kMeterForegroundIntervalMs;
using gui::paint_cadence::Visibility;

// meter_main / meter_panel：声音锁表头画在主窗口上 / 画在托盘快捷面板上
// （默认都没有表头，这样既有用例全部落到「没有表头」的旧行为上，等价于改造前的契约回归）。
constexpr Inputs make(Visibility v, bool sub, bool tick, bool bucket, bool meter_main = false,
                      bool meter_panel = false) {
  return Inputs{v, sub, tick, bucket, meter_main, meter_panel};
}

// 隐藏 / 最小化：绝不重绘（InvalidateRect 对隐藏窗口是无用脏标记，整窗重绘纯浪费），
// 但心跳保留；无亚秒内容时降空闲档。
void test_hidden_never_repaints() {
  const Decision d = decide(make(Visibility::Hidden, false, true, true));
  CHECK(!d.repaint, "隐藏时不重绘（即便秒级页跨秒）");
  CHECK(d.timer_interval_ms == kIdleIntervalMs, "隐藏且无亚秒内容时空闲档心跳");
  // 亚秒内容在途（如休眠 Grace 对话框开着时窗口被最小化）：心跳必须回活跃档，
  // 到期判定不能因为看不见窗口而降到 1s。
  const Decision d2 = decide(make(Visibility::Hidden, true, false, false));
  CHECK(!d2.repaint, "隐藏时不因亚秒内容而重绘");
  CHECK(d2.timer_interval_ms == kActiveIntervalMs, "隐藏但有亚秒内容时心跳保持活跃档");
}

// 亚秒内容优先级最高：反悔窗口 / 对话框 / Toast / 升级进度期间，前台后台都是
// 活跃档 + 每拍重绘。
void test_subsecond_content_wins() {
  const Decision fg = decide(make(Visibility::Foreground, true, false, false));
  CHECK(fg.timer_interval_ms == kActiveIntervalMs, "前台亚秒内容心跳 200ms");
  CHECK(fg.repaint, "前台亚秒内容每拍重绘");
  const Decision bg = decide(make(Visibility::Background, true, true, true));
  CHECK(bg.timer_interval_ms == kActiveIntervalMs, "后台亚秒内容心跳不得降到 1s");
  CHECK(bg.repaint, "后台亚秒内容每拍重绘");
}

// 后台可见（失焦 / 被遮挡）：心跳降空闲档，秒级页跨秒才重绘（数字仍每秒走）。
void test_background_uses_idle_cadence() {
  const Decision d = decide(make(Visibility::Background, false, true, true));
  CHECK(d.timer_interval_ms == kIdleIntervalMs, "后台可见时空闲档心跳");
  CHECK(d.repaint, "后台秒级页跨秒重绘（1Hz，数字继续走）");
  CHECK(!decide(make(Visibility::Background, false, true, false)).repaint,
        "后台秒级页未跨秒不重绘");
  CHECK(!decide(make(Visibility::Background, false, false, true)).repaint,
        "后台静态页即便跨秒也不重绘");
  const Decision s = decide(make(Visibility::Background, false, false, false));
  CHECK(s.timer_interval_ms == kIdleIntervalMs, "后台静态页也是空闲档心跳");
}

// 前台：周期保持活跃档（悬浮提示 450ms 手感依赖 200ms 节拍），纯秒级页只在跨秒
// 的那一拍重绘 —— 这是「5Hz → 1Hz、视觉零差异」的主收益场景。
void test_foreground_second_ticker_repaints_on_bucket_only() {
  const Decision d = decide(make(Visibility::Foreground, false, true, true));
  CHECK(d.timer_interval_ms == kActiveIntervalMs, "前台秒级页心跳保持 200ms");
  CHECK(d.repaint, "前台秒级页跨秒重绘");
  CHECK(!decide(make(Visibility::Foreground, false, true, false)).repaint,
        "前台秒级页未跨秒不重绘（同秒内 5Hz 全是白画）");
}

// 前台静态页：纯事件驱动，不重绘；心跳仍 200ms（悬浮提示延时靠节拍驱动）。
void test_foreground_static_page() {
  const Decision d = decide(make(Visibility::Foreground, false, false, false));
  CHECK(d.timer_interval_ms == kActiveIntervalMs, "前台静态页心跳 200ms");
  CHECK(!d.repaint, "前台静态页不重绘");
  // 跨秒标志对静态页无意义：即便残留 true 也不得触发重绘。
  CHECK(!decide(make(Visibility::Foreground, false, false, true)).repaint,
        "前台静态页跨秒标志不触发重绘");
}

// 声音锁表头档：50ms（20Hz），只在「有表头在显示」且窗口非隐藏时启用。
// 表头（声音锁三频段条）走**独立定时器**：它的档位与逻辑心跳互不影响，每条准入/退出条件
// 都要钉死 —— 误开一次就是整窗 GDI+ 10Hz 白画（实测约 8ms/帧 → ~8% 单核）。
void test_sound_lock_meter_cadence() {
  // 前台 + 表头在主窗口上：表头 100ms，逻辑心跳仍是 200ms。
  const Decision fg = decide(make(Visibility::Foreground, false, false, false, true, false));
  CHECK(fg.meter_interval_ms == kMeterForegroundIntervalMs, "前台显示表头 → 10Hz 表头档");
  CHECK(fg.meter_repaint_main, "表头在主窗口上 → 表头档要重画主窗口");
  CHECK(fg.timer_interval_ms == kActiveIntervalMs,
        "逻辑心跳不受表头影响（仍是 200ms，不是被拖到 10Hz）");
  CHECK(!fg.repaint, "表头重绘不再由逻辑心跳触发（独立定时器负责，避免白跑四倍心跳）");

  // 后台可见（失焦 / 被挡住）：表头降到 2Hz —— 看得见但不聚焦，不值得 10Hz 整窗重绘。
  const Decision bg = decide(make(Visibility::Background, false, false, false, true, false));
  CHECK(bg.meter_interval_ms == kMeterBackgroundIntervalMs, "后台可见时表头降到 2Hz");
  CHECK(bg.meter_repaint_main, "后台可见但表头仍在主窗口上 → 仍要重画主窗口");
  CHECK(bg.timer_interval_ms == kIdleIntervalMs, "后台的逻辑心跳照旧降到空闲档");

  // 隐藏/最小化：表头定时器**直接关掉**（0），且不重画 —— 音频采集与压制由音频线程独立完成。
  const Decision hidden = decide(make(Visibility::Hidden, false, false, false, true, false));
  CHECK(hidden.meter_interval_ms == 0, "隐藏时关掉表头定时器");
  CHECK(!hidden.meter_repaint_main, "隐藏时表头不重画");
  CHECK(hidden.timer_interval_ms == kIdleIntervalMs, "隐藏时逻辑心跳仍是空闲档");

  // 表头只在快捷面板上（主窗口隐藏到托盘）：面板刚被右键点开，此刻用户正看着它，
  // 因此保持 10Hz；但**不重画主窗口**（它藏起来了，画了也没人看）。
  const Decision panel_hidden = decide(make(Visibility::Hidden, false, false, false, false, true));
  CHECK(panel_hidden.meter_interval_ms == kMeterForegroundIntervalMs,
        "只有面板显示表头时保持 10Hz（用户刚点开就在看它）");
  CHECK(!panel_hidden.meter_repaint_main, "面板表头档不重画主窗口");

  // 面板 + 主窗口同时显示（窗口失焦）：两者都要重画，取面板档。
  const Decision both = decide(make(Visibility::Background, false, false, false, true, true));
  CHECK(both.meter_interval_ms == kMeterForegroundIntervalMs, "面板可见时取 10Hz");
  CHECK(both.meter_repaint_main, "主窗口也在显示表头 → 一并重画");

  // 表头不影响亚秒内容与秒级页：Grace 倒计时、秒级数字照旧。
  const Decision with_sub = decide(make(Visibility::Foreground, true, false, false, true, false));
  CHECK(with_sub.repaint, "有表头时亚秒内容仍每拍重绘（逻辑心跳不受表头影响）");
  CHECK(with_sub.timer_interval_ms == kActiveIntervalMs, "有表头时亚秒内容仍是活跃档");
  const Decision hidden_sub = decide(make(Visibility::Hidden, true, false, false, false, false));
  CHECK(hidden_sub.timer_interval_ms == kActiveIntervalMs, "隐藏+亚秒内容仍保持活跃档");
  CHECK(!hidden_sub.repaint, "隐藏+亚秒内容也不重绘");
  CHECK(!decide(make(Visibility::Foreground, false, true, false, true, false)).repaint,
        "有表头时秒级页未跨秒不重绘");
  CHECK(decide(make(Visibility::Foreground, false, true, true, false, false)).repaint,
        "没有表头时秒级页跨秒照旧重绘");

  // 没有表头（声音锁关闭 / 不在显示页 / 面板没开）：表头定时器必须关掉，不残留任何节拍。
  const Decision off = decide(make(Visibility::Foreground, false, false, false, false, false));
  CHECK(off.meter_interval_ms == 0, "没有表头时关掉表头定时器");
  CHECK(off.timer_interval_ms == kActiveIntervalMs, "没有表头时前台回到活跃档");
  CHECK(!off.repaint, "没有表头时前台静态页不重绘");
}

void test_home_refresh() {
  using namespace gui::paint_cadence;
  HomeFrame frame{};
  CHECK(can_refresh_home(frame, frame, false), "主页结构稳定时只更新时钟");
  CHECK(!can_refresh_home(frame, frame, true), "对话框和提示必须整帧绘制");
  auto next = frame;
  ++next.revision;
  CHECK(!can_refresh_home(frame, next, false), "计划改变后刷新侧栏与按钮");
  next = frame;
  next.keeping = true;
  CHECK(!can_refresh_home(frame, next, false), "保持清醒开始或结束时重建命中表");
  next = frame;
  next.warning = true;
  CHECK(!can_refresh_home(frame, next, false), "休眠警告改变卡片坐标");
  next = frame;
  ++next.program_count;
  CHECK(!can_refresh_home(frame, next, false), "软件计划角标不能滞后");
  next = frame;
  ++next.width;
  CHECK(!can_refresh_home(frame, next, false), "缩放后旧缓存不可复用");
  CHECK(!show_main_meter(false, true), "单独显示页不再刷新音量表头");
  CHECK(show_main_meter(true, true), "音量页继续刷新声音锁");
  CHECK(!show_main_meter(true, false), "声音锁关闭时不刷新");
}

// 周期常量是契约的一部分：改了任何一档都会直接改变省电效果与交互精度。
void test_interval_constants() {
  CHECK(kActiveIntervalMs == 200, "活跃档为 200ms");
  CHECK(kIdleIntervalMs == 1000, "空闲档为 1000ms");
  CHECK(kMeterForegroundIntervalMs == 100,
        "表头前台档 100ms（10Hz）：实测整窗重绘约 8ms/帧，20Hz 要多付一倍 CPU 而观感无差");
  CHECK(kMeterBackgroundIntervalMs == 500, "表头后台档 500ms（2Hz）");
  CHECK(kActiveIntervalMs < kIdleIntervalMs, "逻辑心跳两档严格递增");
}

}  // namespace

int main() {
  test_hidden_never_repaints();
  test_subsecond_content_wins();
  test_background_uses_idle_cadence();
  test_foreground_second_ticker_repaints_on_bucket_only();
  test_foreground_static_page();
  test_sound_lock_meter_cadence();
  test_home_refresh();
  test_interval_constants();
  if (g_fail == 0) {
    std::printf("\n全部重绘节拍测试通过\n");
    return 0;
  }
  std::printf("\n%d 项重绘节拍测试失败\n", g_fail);
  return 1;
}
