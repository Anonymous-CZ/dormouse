// 截图覆盖层（3.23.0）：全屏选区 + 标注编辑 + 工具栏。
//
// 实现路线是「**先抓后画**」（见 screenshot/capture.h 的说明）：抓屏发生在窗口显示之前，
// 因此覆盖层永远不会出现在自己的截图里，也不需要 sniplite 那套 1×1 poke 窗口 +
// DeferWindowPos 的技巧。窗口本身就是一块覆盖整个虚屏的 WS_POPUP，
// 每次 WM_PAINT 把「原图 + 暗幕 + 选区 + 标注 + 工具栏」重画进后备位图再 BitBlt。
//
// 生命周期（与 GdiplusShutdown 的顺序是硬约束）：
//   begin() → （用户交互）→ 结束 → teardown()
// teardown() 由 window.cpp 的退出清理序列在 GdiplusShutdown 之前调用。
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

#include "gui/annot_math.h"
#include "gui/screenshot_naming.h"
#include "gui/shot_toolbar_config.h"

namespace gui::screenshot_overlay {

// 截图的可配置项快照（由截图页在发起截图时传入；覆盖层自己不读 config.toml）。
struct Options {
  std::string backend = "auto";  // "auto" | "gdi" | "dxgi"
  int detect_level = 1;          // 0 整窗 / 1 控件 / 2 UIA（取值同 snap::Level）
  int theme = 0;                 // 0 跟随系统 / 1 亮 / 2 暗（工具栏与提示）
  bool exit_ask = true;          // 有选区/标注时退出需确认
  std::wstring save_dir;         // 空 = 系统「图片」目录
  int name_template = 0;         // 0..6（见 screenshot_naming.h）
  screenshot_naming::Format format = screenshot_naming::Format::Png;
  int jpeg_quality = 90;
  bool also_save = false;        // 复制到剪贴板时同时落盘
  uint32_t color = 0xFFFF3B30;   // 默认标注色（ARGB）
  int thickness = 3;             // 默认线宽
  bool pin_top = true;           // 贴图恒置顶
  bool pin_border = true;        // 贴图悬停时画高亮边框
  // 长截图开关（3.33.2）：开着时「光标落在选区内滚动滚轮」= 请求长截图会话。
  // 覆盖层自己不读 config.toml，所以由 screenshot_host::build_options 填进来。
  bool long_on_scroll = false;
  // 工具栏可配置项（3.42.0）：显示哪些按钮 / 顺序 / 每个按钮的快捷键。
  // 覆盖层自己不读 config.toml，同样由 screenshot_host 拍一份快照填进来。
  shot_toolbar_config::Config toolbar;
};

// 发起一次截图。失败返回 false 并填真因（枚举不到显示器 / 建不出 DIB / 窗口创建失败）。
// **必须从 UI 线程调用**（会建窗口、抓屏走 GDI）。
bool begin(const Options& opt, std::string& error);

// ── 长图标注编辑（3.34.0）──
//
// 长截图会话拼出一张比屏幕高得多的图，用户要在上面标注/马赛克。本入口让覆盖层以
// 「虚拟画布」方式打开：画布可缩放（Ctrl+滚轮，锚点固定）与纵向滚动（滚轮）、
// 可平移（中键 / 空格+左键 / 指针工具拖空白处）；11 种标注工具全部可用，
// 马赛克与放大标注的取样源是**长图本身**（见 RenderContext 的 vx/vy 语义）。
//
// 所有权：bgra 与 doc 都由调用方（长截图会话）持有 —— 编辑期间会话冻结抓帧、
// 画布不 realloc，覆盖层只借指针；返回后标注仍留在会话里，继续拼接不会让标注错位
// （标注存的是画布行坐标，画布只向下增长）。
// 结束回调：output_done = 复制/保存/贴图成功；cancelled = Esc / 关闭返回。
// 两者都要让会话恢复（前者回执、后者继续拼接），所以回调**一定会被调用一次**。
//
// focus_row：打开时把这一画布行放到视口上部三分之一处（0 = 从长图顶部开始）。
// 会话传「当前拼接位置」，用户点「标注」看到的就是自己刚滚到的那一段 ——
// 否则长图几千行，用户得自己滚回去找（这是标注流程最大的摩擦点）。
using CanvasFinish = void (*)(void* ctx, bool output_done, bool cancelled);
bool begin_canvas_edit(const void* bgra, int w, int h, int pitch, int focus_row,
                       annot_math::Doc* doc, const Options& opt, CanvasFinish cb, void* ctx,
                       std::string& error);

// ── 贴图编辑（3.42.0 / 3.42.x 改成就地窗口）──
//
// 贴图右键勾选「编辑图片」进入：编辑器窗口**贴在贴图原位**（尺寸=贴图显示尺寸 + 底部一条
// 操作栏），不再铺满整屏、也不切到独立编辑页。复用全部 11 种工具并额外提供裁切；
// 点「完成」把标注合成进工作图、经回调交回调用方写回贴图。
// 所有权：bgra 会在入口复制进一份**自有可变**缓冲（裁切要重分配），调用方之后无需保活。
// display_w/display_h：贴图当前显示尺寸（= 原图 w/h 按缩放百分比换算），由调用方算好传入；
// 编辑器窗口据此定位在原位并保持视觉尺寸不变。
// 回调：applied=true 时 pixels/w/h 是合成后的成品（供写回）；applied=false 表示取消，
// pixels 为空、调用方原样恢复贴图。回调**一定会被调用一次**。
using PinEditFinish = void (*)(void* ctx, bool applied, std::vector<uint8_t> pixels, int w, int h);
bool begin_pin_edit(const void* bgra, int w, int h, POINT screen_pos, int display_w, int display_h,
                    const Options& opt, PinEditFinish cb, void* ctx, std::string& error);

bool active();
HWND hwnd();

// 覆盖层结束时的回调（Toast 文案由覆盖层给，主窗口负责显示）。
// 用函数指针而不是 std::function：覆盖层是纯 C 风格 Win32 模块，
// 回调只在 UI 线程触发，不需要捕获生命周期。
using FinishCallback = void (*)(void* ctx, const std::string& message, bool error_like);
void set_finish_callback(FinishCallback cb, void* ctx);

// 最近一次抓屏的诊断信息（截图页展示「实际后端 / 回退真因 / 耗时」）。
struct Diagnostics {
  std::string backend_used;  // "gdi" | "dxgi"
  std::string note;          // 回退或部分失败的真因（空 = 一切正常）
  int64_t grab_ms = 0;
  int monitor_count = 0;
  bool gaps = false;
  // 覆盖层是否成功抢到前台（3.23.3）。前台是提权窗口时会为 false —— 那时窗口虽然显示，
  // 键盘却不在我们这里，需要用户点一下；screenshot.log 里也记了这一项，便于对账。
  bool activated = false;
  // 最近一次结束的选区（虚屏坐标，结束时 g.sel 的快照）。
  // 结束回调返回后 teardown 会清零 g.sel，回调本身拿不到。
  RECT last_sel{};
  // 本次结束是不是「进入长截图」（3.33.2）。用户在选区内滚轮时置位，
  // 宿主据此跳过普通截图的收尾文案、转而启动拼接会话。
  bool long_request = false;
  // 本次是否真的产出了截图（复制 / 保存 / 贴图成功）。按 Esc 取消也是
  // error_like=false，所以要区分「完成」与「取消」只能看这一项（诊断用）。
  bool captured = false;
};
const Diagnostics& diagnostics();

// 立刻取消（进程退出时用；不等确认）。
void teardown();

// 调试：把工具栏全部图标画成一行（供 `--debug-glyphs=PATH` 离屏验收）。
//
// 为什么需要它：工具栏只在「已拖出选区、进入编辑阶段」时出现，而那一步在自动化里做不到
// （要模拟鼠标拖拽且覆盖层是全屏置顶窗口）。图标画错时用户只能靠肉眼截图反馈，
// 而这里几秒钟就能出一张对照图 —— 图标回归的门槛因此从「手动截图」降到「跑一条命令」。
// gfx 是 Gdiplus::Graphics*（头文件不引 gdiplus，保持与本工程其它模块一致的前置声明风格）。
void debug_render_glyphs(void* gfx, float x, float y, float cell);

}  // namespace gui::screenshot_overlay
