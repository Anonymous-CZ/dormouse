// 长截图会话（3.31.0）：截图后用户滚动页面，工具实时拼接成长图。
//
// 与 screenshot_overlay 的「先抓后画」不同：会话**持续抓屏**（每 30ms 一次），
// 因此三个窗口全部设 WDA_EXCLUDEFROMCAPTURE —— 否则自己的提示条会出现在
// 下一帧里，拼接画面被自己的 UI 污染。
//
// 窗口结构（sniplite 同款）：
//   · frame：全屏 WS_POPUP，环形 region（全屏减选区内孔）—— 选区内的鼠标
//     穿透到目标页面继续滚动，选区外被拦截防误点；MA_NOACTIVATE 不抢焦点；
//     Enter/Esc 走 RegisterHotKey（模态语义：会话期间 Enter=保存、Esc=取消，
//     与页面文本输入互斥 —— 长截图是显式模态操作）。
//   · bar：选区下方的提示条（状态文字 + 保存按钮）。
//   · view：选区右缘的缩略图预览条（拼接进度 + 实时高度读数）。
//
// 抓屏不走 screenshot::take（整虚屏 20~60ms，30ms 轮询下会卡 UI 线程），
// 直接 GDI BitBlt 选区（2~5ms，sniplite grab() 同款）。
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>

#include <string>

#include "gui/screenshot_naming.h"

namespace gui::screenshot_scroll {

struct Options {
  std::wstring save_dir;  // 空 = 系统「图片」目录
  int name_template = 0;  // 0..6（见 gui/screenshot_naming.h）
  screenshot_naming::Format format = screenshot_naming::Format::Png;
  int jpeg_quality = 90;
  bool also_save = false;  // 复制到剪贴板时同时落盘
};

// 开始长截图会话（sel = 选区，虚屏物理像素坐标）。失败返回 false 并填 error。
// **必须从 UI 线程调用**（建窗口、BitBlt、RegisterHotKey 都有线程亲和性）。
bool begin(const RECT& sel, const Options& opt, std::string& error);

// 立即结束（退出路径共用；不等确认 —— 调用方负责先确认）。
void end();

bool active();
HWND hwnd();

}  // namespace gui::screenshot_scroll
