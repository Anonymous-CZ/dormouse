// 单元测试：CF_DIB 像素布局的纯逻辑（screenshot/dib_math.h）。
// 这些错误在程序内部看不出来，粘到画图 / Word 才暴露：行序写反 → 图上下颠倒；
// 按源行距而不是 w*4 取行 → 带行尾填充的图被切歪；总字节算错 → 剪贴板只拿到半张图。
#include <cstdint>
#include <cstdio>
#include <limits>
#include <vector>

#include "screenshot/dib_math.h"

namespace {

int g_fail = 0;

#define CHECK(cond, name)                                                     \
  do {                                                                        \
    if (cond) {                                                               \
      std::fprintf(stderr, "[PASS] %s\n", name);                              \
    } else {                                                                  \
      std::fprintf(stderr, "[FAIL] %s\n", name);                              \
      ++g_fail;                                                               \
    }                                                                         \
  } while (0)

void test_dimensions() {
  CHECK(screenshot::dib::dimensions_valid(1, 1), "最小 1x1 位图合法");
  CHECK(screenshot::dib::dimensions_valid(3840, 2160), "4K 尺寸合法");
  CHECK(!screenshot::dib::dimensions_valid(0, 10), "宽为 0 非法");
  CHECK(!screenshot::dib::dimensions_valid(10, 0), "高为 0 非法");
  CHECK(!screenshot::dib::dimensions_valid(-1, 10), "负宽非法");
  CHECK(!screenshot::dib::dimensions_valid(std::numeric_limits<int>::max(),
                                            std::numeric_limits<int>::max()),
        "像素区超过 DWORD biSizeImage 的极大尺寸被判非法");
  CHECK(screenshot::dib::row_bytes(3) == 12, "32bpp 行字节 = w*4");
  CHECK(screenshot::dib::pixel_bytes(3, 2) == 24, "像素区字节 = w*h*4");
  CHECK(screenshot::dib::total_bytes(3, 2) == 40 + 24, "CF_DIB 总字节 = 头 + 像素");
}

void test_bottom_up_flip_and_pitch() {
  const int W = 3, H = 3;
  const int pitch = W * 4 + 4;  // 故意带 4 字节行尾填充，验证不把 padding 拷进去
  std::vector<uint8_t> src(static_cast<std::size_t>(pitch) * H, 0xEE);
  for (int y = 0; y < H; ++y) {
    for (int x = 0; x < W * 4; ++x) {
      src[static_cast<std::size_t>(y) * pitch + x] =
          static_cast<uint8_t>(y * 16 + x + 1);
    }
  }
  std::vector<uint8_t> dst(screenshot::dib::pixel_bytes(W, H), 0);
  screenshot::dib::copy_bgra_bottom_up(dst.data(), src.data(), W, H, pitch);
  bool ok = true;
  for (int y = 0; y < H; ++y) {
    const int sy = H - 1 - y;  // DIB 第 y 行来自源图倒数第 y 行
    for (int x = 0; x < W * 4; ++x) {
      ok = ok && dst[static_cast<std::size_t>(y) * W * 4 + x] ==
                     src[static_cast<std::size_t>(sy) * pitch + x];
    }
  }
  CHECK(ok, "自顶向下源按行倒序写入自底向上 DIB，且不混入源行尾填充");
  CHECK(dst[0] == src[static_cast<std::size_t>(H - 1) * pitch] &&
            dst.back() == src[static_cast<std::size_t>(W * 4 - 1)],
        "首行是源图最后一行、末行是源图第一行（防上下颠倒）");

  std::vector<uint8_t> single(screenshot::dib::pixel_bytes(2, 1), 0);
  const uint8_t one[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  screenshot::dib::copy_bgra_bottom_up(single.data(), one, 2, 1, 8);
  CHECK(single == std::vector<uint8_t>(one, one + 8), "单行图拷贝保持字节原样");
}

}  // namespace

int main() {
  test_dimensions();
  test_bottom_up_flip_and_pitch();
  if (g_fail != 0) {
    std::fprintf(stderr, "\n%d check(s) FAILED\n", g_fail);
    return 1;
  }
  std::fprintf(stderr, "\nall checks passed\n");
  return 0;
}
