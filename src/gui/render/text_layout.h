// Canvas 版文本截断 / 折行：测量走当前 Canvas 后端，算法复用 gui::text_layout。
#pragma once

#include <cstddef>
#include <string>
#include <vector>

#include "gui/render/canvas.h"
#include "gui/text_layout.h"

namespace gui::render {

inline std::string ellipsize(Canvas& canvas, const std::string& text, FontRole font,
                             float max_w) {
  return text_layout::ellipsize(text, max_w,
                                [&](const std::string& s) { return canvas.measure_text(s, font).width; });
}

inline std::vector<std::string> wrap_text(Canvas& canvas, const std::string& text, FontRole font,
                                          float max_w, std::size_t max_lines) {
  return text_layout::wrap_text(
      text, max_w, max_lines,
      [&](const std::string& s) { return canvas.measure_text(s, font).width; });
}

}  // namespace gui::render
