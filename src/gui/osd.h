// 热键数值提示浮层（OSD）：第四个顶层小窗（主窗口 / 快捷面板 / 置顶倒计时提醒之后）。
//
// 为什么需要它：3.16.0 的全局热键只把新值写进 UiState::display 再重绘主窗口
//（commands.cpp 的 apply_hotkey，源码注释「不弹 Toast：热键是连续触发的」）。而热键的
// 典型用法恰恰是主窗口在托盘 / 最小化 / 被别的软件盖住的时候 —— 那时屏幕上没有任何反馈。
//
// 与 power_alert 同源（懒创建顶层窗 + 双缓冲 + SetWindowRgn 圆角 + 纯逻辑几何头），
// 但三处语义刻意相反：
//   - 显示条件：**总是显示**，不看主窗口是否在前台（热键可能在任意时刻按下，用户可能正看着
//     设置页）。不要顺手把 power_alert 的 main_window_attended() 抑制搬进来；
//   - 生命周期：由 deadline 驱动（0.8s 保持 + 0.6s 淡出后自毁），不是常驻状态；
//   - 交互：无。WS_EX_TRANSPARENT 点击穿透，因此没有命中表 / hover / 鼠标消息。
//
// 浮层脚手架（release_backbuffer / apply_region / 双缓冲重建段）已在 quick_panel.cpp、
// power_alert.cpp、osd.cpp 各有一份；**第四份出现时必须抽公共件**，别再复制这一套。
//
// 线程契约（与 quick_panel / power_alert 一致）：
//   - 所有 API 只在 UI 线程调用；
//   - **绝不抢焦点**：WS_EX_NOACTIVATE + SWP_NOACTIVATE，不做 SetForegroundWindow，
//     也绝不 SetFocus —— 热键常常是在别的软件里打字时按下的；
//   - 显示的**数值**由调用方按「显示页同一口径」取好后传进来（View），本模块不认识 UiState；
//   - 每拍由 window.cpp 的 kTimerUI 心跳调 update()（与 power_alert::update 同位，不进重绘门控）。
#pragma once

namespace gui {
namespace osd {

enum class Kind { Volume, Brightness };

// 本帧要展示的内容。
//
// 副行文案的优先级是 **unsupported > muted > adjusted_monitors**（`subtitle_text` 是唯一
// 真源，绘制与定位都必须问它）。当前 apply_hotkey 的两处 View 互斥（音量视图不会置
// unsupported，亮度视图不会置 muted），将来若出现同时置位的场景，「静音中」会被「不支持」
// 盖掉 —— 这是有意的优先级，不是 bug。
struct View {
  Kind kind = Kind::Volume;
  // 主值百分比（0~100）。unsupported = true 时被忽略（主值区写「不支持」）。
  int percent = 0;
  // 音量：系统处于静音（热键改的是音量值，不解除静音）→ 副行「静音中」。
  bool muted = false;
  // 亮度：光标所在屏不支持亮度调节（读不到 / 无 DDC 与 WMI 通道）→ 主值区写「不支持」。
  bool unsupported = false;
  // 亮度：本次实际下发的屏数（< 2 且非 unsupported 时不显示副行）。
  int adjusted_monitors = 0;
};

// 热键命中时调一次。连续触发只重设起点（数字实时刷新、不重播出现动画、不闪）。
// 窗口懒创建；创建失败时静默降级（只是没有提示，热键本身照常生效）。
void show(const View& v);

// 每拍调一次：重算 alpha、到点隐藏。未显示时空操作（幂等）。
void update();

// 显示中（含淡出段）→ 计入 paint_cadence 的亚秒内容，把主窗口心跳锁在 200ms 档。
// 注意这是**必要条件而非充分条件**：淡出窗口（现在 0.6s）必须比心跳周期（200ms）宽得多才
// 能在采样网格上采到中间 alpha —— 少了这一条，主窗口在托盘里时淡出仍会被整段跳过。
bool active();

// 退出路径调用：销毁窗口并释放位图 / DC。必须在 reset_font_cache() 与 GdiplusShutdown
// 之前（位图与自绘字体都是 GDI+ 对象，留到 GDI+ 关闭之后析构会访问冲突）。
void teardown();

}  // namespace osd
}  // namespace gui
