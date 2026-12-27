// 输入控件（EDIT）管理。
//
// 设计要点：
//  - 控件按语义名登记（"plan_value" 等），绘制层只管摆放矩形；
//  - 子类化过程用 GWLP_USERDATA 存对象指针做 O(1) 派发 —— 原先每条消息线性
//    遍历整张表，且未命中时错误地回落到 DefWindowProcW（对已子类化窗口是错的）；
//  - 文本一律走 W 系列 API + UTF-8 ↔ UTF-16 转换。原先用 SetWindowTextA /
//    GetWindowTextA 传 UTF-8 字节，Windows 按 ANSI 代码页（GBK）解释，备注栏
//    填中文会双向乱码；
//  - 摆放时会按 FrameContext::content_clip() 判定可视性：EDIT 是子控件，
//    不参与 GDI+ 裁剪，设置页滚动时若不隐藏会飘到卡片外面；
//  - **控件必须比页面画的外框小一圈**：原生 EDIT 是不透明子窗口，与外框同尺寸时
//    会把 draw_rounded_stroke 画的圆角描边整个盖住（用户看到的是 WS_EX_CLIENTEDGE
//    的系统立体边）。因此这里去掉立体边、按字体行高在框内垂直居中，并把底色
//    设成卡片色 —— 详见 gui/edit_math.h 与 place() 的注释；
//  - **只有一种控件**（3.15.0 起）：原生 EDIT。钟点（"HH:MM"）也是普通 EDIT 文本 ——
//    原先那档「原生 DTP 时间选择器」已退役，原因是它不吃 WM_CTLCOLOREDIT：深色主题下
//    永远是一块白底输入框，且内边距 / 字体 / 边框都无法与自绘界面统一。选钟点改由页面上的
//    时钟按钮弹出**自绘**面板（overlays.cpp 的 DlgKind::PickTime），控件侧只剩文本读写；
//    字段共用同一份命中槽位（ui_ids.h 的 edit_frame_cmd），槽位由登记顺序推出、运行期按名查表；
//  - 页面的正确用法是一句 edit_fields::draw_frame(fc, name, rect)：
//    它会「查焦点 → 画描边（聚焦=accent）→ 注册外框点击命中 → 摆放控件」。
#pragma once

#include <optional>
#include <string>

#include <windows.h>

#include "gui/frame_context.h"
#include "gui/ui_state.h"

namespace gui::edit_fields {

// 创建全部输入控件并子类化（主窗口创建后调用一次）。
// binding 指向 UiState 内的字符串字段，失焦时自动写回（钟点字段就是 "HH:MM" 文本）。
void create(HWND parent, UiState& st);

// 主窗口销毁后调用：清空登记并释放配色画刷，避免悬挂句柄与 GDI 对象泄漏。
void teardown();

// DPI 变化时重建并按新 DPI 下发字体到各控件（WM_DPICHANGED 时由 window.cpp 调用）。
// 顺带刷新字体行高缓存 —— 垂直居中按行高算，不同步会让高 DPI 下的居中出现偏移。
void rebuild_edit_font();

// 页面专用入口：画外框描边（聚焦时用主色）+ 注册「点框聚焦」命中 + 摆放控件。
// 页面不要自己再调 draw_rounded_stroke / place，否则描边与控件的几何会各写一份。
void draw_frame(FrameContext& fc, const char* name, const RectF& rect);

// 把输入框摆放到 rect（窗口客户区坐标），并按可视区判定显隐。
void place(FrameContext& fc, const char* name, const RectF& rect);

// 按当前页面 / 表单状态刷新可见性（切页、开合表单后调用）。
void update_visibility(const UiState& st);

// ── 浮层（提示气泡 / 自绘下拉）的避让矩形（逻辑单位，3.14.2 / 3.23.8）──
//
// 为什么要它：原生 EDIT 是**真实子窗口**，永远画在 GDI 自绘的气泡 / 列表之上。浮层落在
// 输入框上时，用户看到的是「列表被下方输入框遮住」（截图页模板下拉展开时正落在「保存目录」
// 框上；计划中心「目标软件」提示落在「备注」框上）。做法：被覆盖的原生输入框在浮层存续期间
// 收起来 —— 浮层本来就要盖住那块区域，收起不会留下空洞；浮层消失后下一帧 place() 自动摆回。
//
// 每帧在画浮层**之前**更新；没有浮层时调 clear_avoid_rect()，否则控件会一直停在收起态。
// hide_focused=false（提示气泡默认）：聚焦中的输入框不参与避让（用户手正在里面打字，
// 抽走比「提示被压住一角」更糟）；hide_focused=true（主动展开的下拉列表）：聚焦的输入框
// 也让开 —— 点下拉前刚敲过保存目录，焦点还在那个框上，不让开列表就仍被它压住。
void set_avoid_rect(float x, float y, float w, float h, bool hide_focused = false);
void clear_avoid_rect();

// 把焦点交给第 index 个登记过的输入框（「点击外框聚焦」的命令处理，index 见 ui_ids.h
// 的 edit_frame_cmd）。找不到时静默返回。
void focus_by_index(int index);
// 在当前页面可见的原生输入框之间循环焦点，供 Tab / Shift+Tab 使用。
void focus_next(bool reverse);

// 父窗口收到 WM_CTLCOLOREDIT 时调用：命中本模块的输入控件则按当前主题设置文字/底色
// 并返回画刷，否则返回 nullptr（调用方回落到 DefWindowProcW）。
// 必须由父窗口应答 —— WM_CTLCOLOREDIT 是发给父窗口的，不是发给 EDIT 自己的。
HBRUSH ctl_color(HDC dc, HWND child);

// 主题切换后调用：子窗口不随父窗口重绘，必须逐个显式重绘，否则会停在旧配色。
void refresh_colors();

// 输入框文本变化（父窗口收到 EN_CHANGE 通知时转发）。
// 用途：占位提示要在「空 ↔ 非空」翻转时整块重绘 —— 否则首个字符只会盖住提示的一部分，
// 剩下的提示像素会残留成幽灵文字；删空最后一个字符时也要让提示重新出现。
// 走 EN_CHANGE 而不是在子类化过程里逐个数消息，是为了把输入法组字、粘贴、撤销、
// 拖放文本等所有改文路径一次覆盖（这些路径的通知都会汇总到 EN_CHANGE）。
void on_text_changed(HWND child);

// 读取当前值（UTF-8）。控件不存在时返回 nullopt。
// 时间类字段返回 "HH:MM"（由控件 SYSTEMTIME 格式化而来：永远 5 字符、24 小时制、无秒）。
std::optional<std::string> text_of(const char* name);

// 写入当前值。时间类字段接受 "HH:MM"（解析失败按 00:00 兜底，不抛异常），并同步更新镜像字段。
void set_text(const char* name, const std::string& value);

}  // namespace gui::edit_fields
