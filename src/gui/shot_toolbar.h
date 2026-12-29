// 截图工具条图标：普通截图覆盖层与长截图会话共用同一套图标绘制。
//
// 为什么要单独成文件：draw_glyph 原本在 screenshot_overlay.cpp 的匿名 namespace 里，
// 长截图会话要画同一套图标就只能复制一份 —— 图标各写两遍必然漂移。3.36.0 起图标
// 改由开源库 Lucide 的矢量路径绘制（见 gui/lucide_icons.h / gui/svg_path.h），
// 这里仍保持**唯一一份**实现，两边都调它。
#pragma once

#include <cstdint>

#include "gui/widgets.h"

namespace gui::shot_toolbar {

// 预设标注色（ARGB）与线宽档位。**只有这一份**：色块高亮、键盘选色、实际落笔三处
// 都要对上，各写一份必然出现「选了红色、画出来是蓝色」这种极难发现的错误。
inline constexpr uint32_t kColors[9] = {0xFFFF3B30, 0xFFFF9500, 0xFFFFCC00, 0xFF34C759,
                                        0xFF32ADE6, 0xFF007AFF, 0xFFAF52DE, 0xFFFFFFFF,
                                        0xFF1C1C1E};
inline constexpr int kSizes[5] = {1, 2, 3, 5, 8};
// 色块中文名（键盘 Shift+1..9 选色时给个明确回执 —— 首个颜色恰好是默认色，
// 选它时画面不变，用户会误以为「Shift+1 没生效」，实测反馈）。
inline constexpr const char* kColorNames[9] = {"红", "橙", "黄", "绿", "青",
                                               "蓝", "紫", "白", "黑"};

// 画一个图标。slot 取值与 ui_ids.h 的 kOverlaySlot* 完全一致（覆盖层直接传自己的 slot，
// 长截图工具条也用同一批常量）。
// gfx 是 Gdiplus::Graphics*：头文件不引 gdiplus，与本工程其它模块的前置声明风格一致。
void draw_glyph(void* gfx, int slot, const RectF& r, const Color& color);

}  // namespace gui::shot_toolbar
