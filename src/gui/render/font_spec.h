// 文本字体表：GUI 层唯一的一份「font 编号 -> 字体规格」映射。
//
// 为什么单独抽出来：GDI+ 绘制、离屏截图、Direct2D 探针和后续 D2D 页面必须用
// 同一张表。以前字体表藏在 widgets.cpp 的匿名命名空间里，任何新后端只能复制一遍，
// 复制后字号 / 字重 / 字体族迟早漂移，表现为「同一页在两种渲染后端下排版不一样」。
//
// 本头不 include <windows.h> / gdiplus / d2d，因此可以在纯单测里直接验证编号映射。
#pragma once

namespace gui::render {

// font 编号沿用历史契约（widgets.h 的 draw_text 参数）：
//   0=正文13 1=次级12 2=标题16 3=大标20 4=等宽20 5=小号11 6=等宽14 7=小号加粗11
enum class FontRole : int {
  Body = 0,
  Secondary = 1,
  Title = 2,
  Display = 3,
  MonoLarge = 4,
  Small = 5,
  Mono = 6,
  SmallBold = 7,
  Count = 8,
};

struct FontSpec {
  const wchar_t* family;
  float size;
  bool bold;
};

inline FontSpec font_spec(FontRole role) {
  switch (role) {
    case FontRole::Secondary: return {L"Segoe UI", 12.0f, false};
    case FontRole::Title: return {L"Segoe UI", 16.0f, false};
    case FontRole::Display: return {L"Segoe UI", 20.0f, false};
    case FontRole::MonoLarge: return {L"Consolas", 20.0f, true};
    case FontRole::Small: return {L"Segoe UI", 11.0f, false};
    case FontRole::Mono: return {L"Consolas", 14.0f, true};
    // SmallBold：与 Small 同字号同族，只多一个字重。悬停占用提示的标题用它 —— 标题与
    // 参数行同字号才能把卡片压薄（原先标题是 4 号，20 号字把卡片撑到 76px 高）。
    case FontRole::SmallBold: return {L"Segoe UI", 11.0f, true};
    case FontRole::Body:
    default: return {L"Segoe UI", 13.0f, false};
  }
}

// 兼容历史 int 编号；越界一律回退正文（与 widgets.cpp 旧实现一致）。
inline FontSpec font_spec(int font) {
  if (font < 0 || font >= static_cast<int>(FontRole::Count)) {
    return font_spec(FontRole::Body);
  }
  return font_spec(static_cast<FontRole>(font));
}

}  // namespace gui::render
