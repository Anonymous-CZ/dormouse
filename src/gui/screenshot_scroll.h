// 长截图会话（3.31.0）：截图后用户滚动页面，工具实时拼接成长图。
//
// 与 screenshot_overlay 的「先抓后画」不同：会话**持续抓屏**（每 30ms 一次），
// 因此三个窗口全部设 WDA_EXCLUDEFROMCAPTURE —— 否则自己的提示条会出现在
// 下一帧里，拼接画面被自己的 UI 污染。
//
// 窗口结构（sniplite 同款）：
//   · frame：全屏 WS_POPUP，环形 region（全屏减选区内孔）—— 选区内的鼠标
//     穿透到目标页面继续滚动，选区外被拦截防误点；MA_NOACTIVATE 不抢焦点；
//     键位走 RegisterHotKey（3.33.3 起与覆盖层对齐：Enter / Ctrl+C = 复制，
//     Ctrl+S = 另存为，Ctrl+T = 贴图，Esc = 取消；3.34.0 加 P = 暂停/继续）。
//     **只占用页面上不用于滚动的键**：PageDown / PageUp / 空格 / 方向键 / Home / End
//     一律留给正在滚动的页面。
//   · bar：选区下方的**常驻标注工具条**（状态文字 + 指针 / 11 工具 / 9 色 / 5 线宽 /
//     撤销 / 重做 / 清空 / 复制 / 保存为 / 贴图 / 关闭）。视觉与覆盖层工具栏同一套
//     卡片 + 图标按钮（gui/shot_toolbar.cpp 一份实现），hover 时左侧状态文字显示
//     「名称 · 键位」。暂停不做按钮，只留 P 键（3.34.1：并排会让用户以为必须先暂停）。
//   · view：选区右缘的**缩略图滚动条**（3.35.6）：缩略图 + 视口指示框；点击 / 按住
//     拖动 / 条身上滚轮 → 合成滚轮事件驱动页面滚动，把左边画面带到长图对应行。
//
// 3.34.0 起会话还有两件事：
//   · 暂停/继续（仅 P 键）：冻结抓帧（画面不变），让用户去页面调试 / 等加载；恢复后靠
//     stitch 的全画布重定位接回原位置。暂停只停抓帧，不销毁窗口、不动画布。
//     **与标注完全解耦**：标注不需要先暂停，暂停状态也不会被标注改写（3.34.1）。
//   · 长图标注（3.35.0 起是**就地标注**，不再进编辑器）：会话持有 annot_math::Doc
//     （坐标是画布行，不是屏幕坐标）。标注画在一个透明的分层窗口上 —— 该窗口
//     `WS_EX_LAYERED | WS_EX_TRANSPARENT`（鼠标完全穿透）并排除出抓屏，所以页面照常
//     滚、标注不会进画布；选区内的左键由低级鼠标钩子截获后 PostMessage 给 frame。
//     指针模式下钩子不拦左键，页面上的按钮仍然点得到。画布只向下增长、永不位移，
//     所以标注一旦落下就永远跟着那段内容；输出时 compose_annotations 把它合进最终图
//     （页脚仍由 build_final_image 补在最后）。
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
#include "gui/shot_toolbar_config.h"

namespace gui::screenshot_scroll {

struct Options {
  std::wstring save_dir;  // 空 = 系统「图片」目录
  int name_template = 0;  // 0..6（见 gui/screenshot_naming.h）
  screenshot_naming::Format format = screenshot_naming::Format::Png;
  int jpeg_quality = 90;
  bool also_save = false;   // 复制到剪贴板时同时落盘（与覆盖层的 finish_copy 同语义）
  bool pin_top = true;      // 贴图恒置顶
  bool pin_border = true;   // 贴图悬停时画高亮边框
  bool exit_ask = true;     // Esc / 关闭时若已拼接内容要先确认（与覆盖层 exit_ask 同语义）
  // 拼接策略（3.34.0，设置页「截图 → 行为」）：
  //   stitch_sticky_top —— 顶部固定区检测（默认开）。sticky 表头/工具条在每一帧的
  //     顶部原样出现，不排除的话 lost 之后它会把视口拉回画布顶部，长图中间多出表头副本。
  //   stitch_side_fixed —— 左右侧栏继承（默认关）。把每行的边距列统一成画布首行，
  //     避免侧栏高亮/独立滚动污染长图（边距列本来就不参与哈希匹配，覆盖是安全的）。
  bool stitch_sticky_top = true;
  bool stitch_side_fixed = false;
  // 工具栏可配置项（3.42.0）：与覆盖层共用同一份配置（显示 / 顺序 / 快捷键）。
  shot_toolbar_config::Config toolbar;
};

// 开始长截图会话（sel = 选区，虚屏物理像素坐标）。失败返回 false 并填 error。
// **必须从 UI 线程调用**（建窗口、BitBlt、RegisterHotKey 都有线程亲和性）。
bool begin(const RECT& sel, const Options& opt, std::string& error);

// 立即结束（退出路径共用；不等确认 —— 调用方负责先确认）。
void end();

bool active();
HWND hwnd();

}  // namespace gui::screenshot_scroll
