#pragma once

#include <algorithm>

namespace gui::scroll_math {

inline float content_bottom(float content_cursor_y) {
  return content_cursor_y;
}

inline float max_scroll(float content_bottom, float viewport_bottom) {
  return std::max(0.0f, content_bottom - viewport_bottom);
}

}  // namespace gui::scroll_math