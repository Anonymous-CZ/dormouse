// 截图输出：编码落盘、剪贴板、另存为对话框（3.23.0）。
//
// 编码复用**已有的 GDI+ 编码器**（window.cpp 的 save_png 就是这条路），不引 WIC /
// libpng：本项目对第三方依赖极保守，而 PNG/JPG/BMP 三格式 GDI+ 全都能写。
//
// 剪贴板刻意写**两种格式**：
//   · CF_DIB（32bpp、自底向上）—— 兼容面最广，老程序（画图、Word、QQ）只认它；
//   · 注册格式 "PNG"（内存编码的 PNG 字节）—— 透明通道与色彩保真，浏览器/现代 IM 优先用它。
// 只写 CF_DIB 会丢掉半透明（我们的截图没有透明，但贴图 pin 的图片可能有）；
// 只写 PNG 则会让一大批老程序粘贴出空白。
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
#include "screenshot/capture.h"

namespace screenshot::image_io {

using gui::screenshot_naming::Format;

// 原始 BGRA 位图落盘。pitch 是行字节数（自顶向下）。jpeg_quality 仅 JPG 生效（1~100）。
// 失败时 error 填真因（目录不可写、编码器缺失、磁盘满……）。
bool save_bgra(const std::wstring& path, const void* bgra, int w, int h, int pitch, Format format,
               int jpeg_quality, std::string& error);

// 把快照的 region（虚屏坐标）+ 标注合成为一张图后落盘。
// 内部会先 render_region，因此**不需要**调用方自己切图。
bool save_region(const screenshot::Snapshot& snap, const std::vector<gui::annot_math::Shape>& shapes,
                 const RECT& region, const std::wstring& path, Format format, int jpeg_quality,
                 std::string& error);

// 复制到剪贴板。owner 用于 SetClipboardData 失败后的错误归属。
bool copy_region(HWND owner, const screenshot::Snapshot& snap,
                 const std::vector<gui::annot_math::Shape>& shapes, const RECT& region,
                 std::string& error);

// 把一个已经编码好的 BGRA 位图直接放进剪贴板（贴图 pin 的「复制」用同一份实现）。
bool copy_bgra(HWND owner, const void* bgra, int w, int h, int pitch, std::string& error);

// 「另存为」。取消返回空串（**不是**错误 —— 调用方不要弹 Toast）。
std::wstring ask_save_path(HWND owner, const std::wstring& suggested,
                           gui::screenshot_naming::Format format);

// 「选择目录」（截图页的「浏览」按钮）。取消返回空串。
std::wstring ask_folder(HWND owner, const std::wstring& current);

// 默认落盘路径：目录 + 模板展开 + 扩展名。
std::wstring default_path(const std::wstring& dir, int template_index, Format format);

// 同名文件已存在时追加 _1 / _2 …（截图工具一秒内连按两次很常见，
// 直接覆盖会让用户丢掉上一张）。最多尝试 999 次，仍冲突就原样返回。
std::wstring unique_path(const std::wstring& path);

// 用户的「图片」目录（%USERPROFILE%\Pictures）。取不到时返回空串，由调用方回退桌面/文档。
std::wstring pictures_dir();

// 把「目录 + 模板 + 格式」组合成最终路径（含去重）。
std::wstring resolve_target(const std::wstring& dir, int template_index, Format format);

// 位图落盘用的临时缓冲（贴图窗口「另存为」时合成一份副本）。
std::vector<uint8_t> region_to_bgra(const screenshot::Snapshot& snap,
                                    const std::vector<gui::annot_math::Shape>& shapes,
                                    const RECT& region, int& out_w, int& out_h);

}  // namespace screenshot::image_io
