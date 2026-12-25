// CF_DIB 像素布局的纯计算（3.41.x）。
//
// 剪贴板的 CF_DIB 约定：BITMAPINFOHEADER 的 biHeight 为正时像素自底向上，而行距必须
// 4 字节对齐。我们的画布是自顶向下 BGRA，写剪贴板时逐行倒序拷贝——顺序写反会让粘到
// 画图里的图上下颠倒；按 w*4 而不是真实 pitch 取行会把带行尾填充的源图切歪。
// 头文件刻意不 include <windows.h>，由 test/test_dib_math.cpp 独立验证。
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>

namespace screenshot::dib {

inline constexpr std::size_t kHeaderBytes = 40;  // sizeof(BITMAPINFOHEADER)

inline bool dimensions_valid(int w, int h) {
  if (w <= 0 || h <= 0) return false;
  const std::size_t ww = static_cast<std::size_t>(w);
  const std::size_t hh = static_cast<std::size_t>(h);
  // 先保证 total_bytes() 不溢出 size_t，再限制像素区能装进 CF_DIB 的 DWORD
  // biSizeImage（超过 4GiB 的位图无法用 BITMAPINFOHEADER 表示）。
  const std::size_t max_pixels = std::numeric_limits<std::size_t>::max() - kHeaderBytes;
  if (ww > (max_pixels / 4u) / hh) return false;
  return ww * hh * 4u <= std::numeric_limits<std::uint32_t>::max();
}

inline std::size_t row_bytes(int w) {
  return static_cast<std::size_t>(w) * 4u;
}

inline std::size_t pixel_bytes(int w, int h) {
  return row_bytes(w) * static_cast<std::size_t>(h);
}

inline std::size_t total_bytes(int w, int h) {
  return kHeaderBytes + pixel_bytes(w, h);
}

// 把自顶向下的 BGRA 行（源行距 pitch 字节）倒序拷进自底向上的 DIB 像素区。
// 调用方保证 dst 至少有 pixel_bytes(w,h) 字节、src 至少有 h*pitch 字节。
inline void copy_bgra_bottom_up(std::uint8_t* dst, const std::uint8_t* src, int w, int h,
                                int pitch) {
  const std::size_t row = row_bytes(w);
  for (int y = 0; y < h; ++y) {
    std::memcpy(dst + static_cast<std::size_t>(h - 1 - y) * row,
                src + static_cast<std::size_t>(y) * static_cast<std::size_t>(pitch), row);
  }
}

}  // namespace screenshot::dib
