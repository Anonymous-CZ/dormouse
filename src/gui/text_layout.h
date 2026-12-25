// 文本截断 / 折行纯逻辑（GDI / Canvas 共用）。
//
// 不 include <windows.h> / gdiplus，测量通过调用方传入的 Measure 回调完成：
//   · widgets.cpp 传 GDI+ 的 measure_text；
//   · render/text_layout.h 传 Canvas::measure_text。
// 这样「按 UTF-8 字符边界截断」「避头尾」「英文单词回退到空格」只有一份实现，
// 不会出现 GDI 页面与 D2D 页面折行点不同、同一条版本历史一行变两行的问题。
#pragma once

#include <algorithm>
#include <cstddef>
#include <string>
#include <vector>

namespace gui::text_layout {

inline std::size_t utf8_len(const std::string& s) {
  std::size_t n = 0;
  for (unsigned char c : s) {
    if ((c & 0xC0) != 0x80) ++n;
  }
  return n;
}

namespace detail {

inline bool starts_with_no_line_start(const std::string& s, std::size_t pos) {
  static const char* const kNoLineStart[] = {"，", "。", "、", "；", "：", "）", "】", "》",
                                             "」", "』", "！", "？", "…", "·"};
  if (pos >= s.size()) return false;
  for (const char* mark : kNoLineStart) {
    const std::string m = mark;
    if (s.compare(pos, m.size(), m) == 0) return true;
  }
  return false;
}

inline std::size_t prev_char_boundary(const std::string& s, std::size_t pos) {
  if (pos == 0) return 0;
  std::size_t cut = pos - 1;
  while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) --cut;
  return cut;
}

}  // namespace detail

template <typename Measure>
std::string ellipsize(const std::string& text, float max_w, Measure measure) {
  if (measure(text) <= max_w) return text;
  std::size_t lo = 0;
  std::size_t hi = utf8_len(text);
  while (lo < hi) {
    const std::size_t mid = (lo + hi + 1) / 2;
    std::size_t cnt = 0;
    std::size_t end = 0;
    for (std::size_t i = 0; i < text.size() && cnt < mid;) {
      std::size_t len = 1;
      const unsigned char c = static_cast<unsigned char>(text[i]);
      if ((c & 0xF0) == 0xF0) len = 4;
      else if ((c & 0xE0) == 0xE0) len = 3;
      else if ((c & 0xC0) == 0xC0) len = 2;
      i += len;
      end = i;
      ++cnt;
    }
    if (measure(text.substr(0, end) + "…") <= max_w) {
      lo = mid;
    } else {
      hi = mid - 1;
    }
  }
  std::size_t cnt = 0;
  std::size_t end = 0;
  for (std::size_t i = 0; i < text.size() && cnt < lo;) {
    std::size_t len = 1;
    const unsigned char c = static_cast<unsigned char>(text[i]);
    if ((c & 0xF0) == 0xF0) len = 4;
    else if ((c & 0xE0) == 0xE0) len = 3;
    else if ((c & 0xC0) == 0xC0) len = 2;
    i += len;
    end = i;
    ++cnt;
  }
  return text.substr(0, end) + "…";
}

template <typename Measure>
std::vector<std::string> wrap_text(const std::string& text, float max_w, std::size_t max_lines,
                                   Measure measure) {
  std::vector<std::string> lines;
  if (text.empty() || max_lines == 0) return lines;
  bool truncated = false;
  std::size_t pos = 0;
  while (pos <= text.size() && lines.size() < max_lines) {
    const std::size_t nl = text.find('\n', pos);
    std::string para = text.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
    while (!para.empty() && (para.back() == '\r' || para.back() == ' ')) para.pop_back();
    while (!para.empty() && lines.size() < max_lines) {
      if (measure(para) <= max_w) {
        lines.push_back(para);
        para.clear();
        break;
      }
      std::size_t lo = 1;
      std::size_t hi = para.size();
      std::size_t best = 0;
      while (lo <= hi) {
        const std::size_t mid = lo + (hi - lo) / 2;
        std::size_t cut = mid;
        while (cut > 0 && (static_cast<unsigned char>(para[cut]) & 0xC0) == 0x80) --cut;
        if (cut == 0) {
          lo = mid + 1;
          continue;
        }
        if (measure(para.substr(0, cut)) <= max_w) {
          best = cut;
          lo = mid + 1;
        } else {
          hi = mid - 1;
        }
      }
      if (best == 0) break;
      if (best < para.size() && best >= 2) {
        const std::size_t sp = para.rfind(' ', best);
        if (sp != std::string::npos && sp >= best / 2) best = sp + 1;
      }
      if (best < para.size() && detail::starts_with_no_line_start(para, best)) {
        const std::size_t back = detail::prev_char_boundary(para, best);
        if (back > 0 && back >= best / 2) best = back;
      }
      lines.push_back(para.substr(0, best));
      para.erase(0, best);
      if (para.empty()) break;
    }
    if (lines.size() >= max_lines) {
      if (!para.empty() || nl != std::string::npos) truncated = true;
      break;
    }
    if (nl == std::string::npos) break;
    pos = nl + 1;
  }
  if (truncated && !lines.empty()) {
    lines.back() = ellipsize(lines.back() + "…", max_w, measure);
  }
  return lines;
}

}  // namespace gui::text_layout
