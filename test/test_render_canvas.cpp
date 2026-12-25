// 单元/冒烟测试：渲染画布抽象（gui/render/canvas.h）与字体表。
//
// 防的症状：
//   · D2D / GDI 两套后端从同一 font 编号取到不同字号或字体族 —— 页面切换后文字突然
//     变大/变轻，离屏截图和实机都能看出来；
//   · D2D 初始化失败时抛异常或崩溃 —— 老系统 / 无 GPU 机器上直接打不开窗口；
//   · D2D 能测量但画不出像素 —— 页面空白，测量结果却“正常”，最难排查；
//   · 两套后端测量宽度差一个数量级 —— 布局按错误宽度裁切，中文被截成“…”；
//   · 越界 font 编号没有回退正文，画出随机字体或访问空指针。
//
// 该测试使用离屏 DIB / GDI+ Bitmap，不创建窗口，可在 CI 无桌面环境运行。
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <string>

#include <objbase.h>
#include <windows.h>
#include <gdiplus.h>

#include "gui/render/canvas.h"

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

namespace render = gui::render;

// 数一张 GDI+ 位图里有多少像素不是接近纯白。用来确认「draw_text 真的落了墨」，
// 而不是只验证 API 返回成功。
int count_ink_gdi(Gdiplus::Bitmap& bmp) {
  Gdiplus::Rect rect(0, 0, bmp.GetWidth(), bmp.GetHeight());
  Gdiplus::BitmapData data{};
  if (bmp.LockBits(&rect, Gdiplus::ImageLockModeRead, PixelFormat32bppARGB, &data) !=
      Gdiplus::Ok) {
    return -1;
  }
  int ink = 0;
  for (UINT y = 0; y < bmp.GetHeight(); ++y) {
    const auto* row = reinterpret_cast<const std::uint8_t*>(data.Scan0) +
                      static_cast<std::size_t>(y) * data.Stride;
    for (UINT x = 0; x < bmp.GetWidth(); ++x) {
      const std::uint8_t b = row[x * 4 + 0];
      const std::uint8_t g = row[x * 4 + 1];
      const std::uint8_t r = row[x * 4 + 2];
      if (r < 240 || g < 240 || b < 240) ++ink;
    }
  }
  bmp.UnlockBits(&data);
  return ink;
}

int count_ink_dib(const std::uint32_t* pixels, int width, int height) {
  int ink = 0;
  for (int i = 0; i < width * height; ++i) {
    const std::uint32_t p = pixels[i];
    const auto b = static_cast<std::uint8_t>(p & 0xff);
    const auto g = static_cast<std::uint8_t>((p >> 8) & 0xff);
    const auto r = static_cast<std::uint8_t>((p >> 16) & 0xff);
    if (r < 240 || g < 240 || b < 240) ++ink;
  }
  return ink;
}

void test_font_table() {
  const render::FontSpec body = render::font_spec(0);
  CHECK(std::wcscmp(body.family, L"Segoe UI") == 0 && body.size == 13.0f && !body.bold,
        "font 0 是正文 13px 常规");

  const render::FontSpec mono = render::font_spec(6);
  CHECK(std::wcscmp(mono.family, L"Consolas") == 0 && mono.size == 14.0f && mono.bold,
        "font 6 是等宽 14px 加粗");

  const render::FontSpec small_bold = render::font_spec(7);
  CHECK(std::wcscmp(small_bold.family, L"Segoe UI") == 0 && small_bold.size == 11.0f &&
            small_bold.bold,
        "font 7 是小号加粗（与 font 5 同字号）");

  const render::FontSpec fallback = render::font_spec(99);
  CHECK(std::wcscmp(fallback.family, L"Segoe UI") == 0 && fallback.size == 13.0f &&
            !fallback.bold,
        "越界 font 编号回退正文，不访问空指针");
}

// GDI+ 后端：测量 + 绘制。
float test_gdi() {
  Gdiplus::Bitmap bmp(520, 140, PixelFormat32bppARGB);
  Gdiplus::Graphics g(&bmp);
  g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAlias);

  auto canvas = render::make_gdi_canvas(&g);
  CHECK(canvas && canvas->valid(), "GDI Canvas 可用");
  canvas->clear(gui::Color(255, 255, 255));

  const std::string text = u8"Dormouse 渲染 123";
  const render::TextMetrics m = canvas->measure_text(text, render::FontRole::Body);
  CHECK(m.width > 20.0f && m.height > 5.0f, "GDI 测量返回非零宽高");

  canvas->draw_text(text, 12.0f, 12.0f, render::FontRole::Body, gui::Color(0, 0, 0));
  const int ink = count_ink_gdi(bmp);
  CHECK(ink > 50, "GDI draw_text 真的写入像素");
  return m.width;
}

// Direct2D 后端：离屏 DIB 上清屏 + 测量 + 绘制。
float test_d2d() {
  constexpr int kW = 520;
  constexpr int kH = 140;

  BITMAPINFO bmi{};
  bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bmi.bmiHeader.biWidth = kW;
  bmi.bmiHeader.biHeight = -kH;  // 负高度 = 自上而下，扫描行序与屏幕一致
  bmi.bmiHeader.biPlanes = 1;
  bmi.bmiHeader.biBitCount = 32;
  bmi.bmiHeader.biCompression = BI_RGB;

  void* bits = nullptr;
  HBITMAP dib = CreateDIBSection(nullptr, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
  CHECK(dib != nullptr && bits != nullptr, "创建 D2D 测试用 DIB");
  if (!dib || !bits) return 0.0f;

  HDC mem = CreateCompatibleDC(nullptr);
  HGDIOBJ old = SelectObject(mem, dib);
  float width = 0.0f;
  {
    auto canvas = render::make_d2d_canvas(mem, kW, kH, 1.0f);
    CHECK(canvas && canvas->valid(), "D2D Canvas 可用（无桌面环境也应能建 DC target）");
    if (canvas && canvas->valid()) {
      canvas->clear(gui::Color(255, 255, 255));
      const std::string text = u8"Dormouse 渲染 123";
      const render::TextMetrics m = canvas->measure_text(text, render::FontRole::Body);
      CHECK(m.width > 20.0f && m.height > 5.0f, "D2D 测量返回非零宽高");
      canvas->draw_text(text, 12.0f, 12.0f, render::FontRole::Body, gui::Color(0, 0, 0));
      width = m.width;
    }
  }  // Canvas 析构会 EndDraw，随后才能安全扫描 DIB 像素

  const int ink = count_ink_dib(static_cast<const std::uint32_t*>(bits), kW, kH);
  CHECK(ink > 50, "D2D draw_text 真的写入像素（不是只测量成功）");

  SelectObject(mem, old);
  DeleteDC(mem);
  DeleteObject(dib);
  return width;
}

void test_invalid_backend() {
  auto bad = render::make_d2d_canvas(nullptr, 0, 0);
  CHECK(bad && !bad->valid(), "D2D 参数非法时返回 invalid 对象，调用方可回退 GDI");
  bad->clear(gui::Color(0, 0, 0));  // 不应崩溃
  bad->draw_text("x", 0, 0, render::FontRole::Body, gui::Color(0, 0, 0));
  CHECK(bad->measure_text("x", render::FontRole::Body).width == 0.0f,
        "invalid Canvas 的所有绘制/测量调用安全空操作");
}

void test_icon_gdi() {
  Gdiplus::Bitmap bmp(100, 100, PixelFormat32bppARGB);
  Gdiplus::Graphics g(&bmp);
  auto canvas = render::make_gdi_canvas(&g);
  canvas->clear(gui::Color(255, 255, 255));
  canvas->draw_icon("M4 6h16M4 12h16M4 18h16", 50, 50, 64, gui::Color(0, 0, 0));
  CHECK(count_ink_gdi(bmp) > 20, "GDI draw_icon 真的写入像素（Lucide 路径能落到画布）");
}

void test_icon_d2d() {
  constexpr int kW = 100;
  constexpr int kH = 100;
  BITMAPINFO bmi{};
  bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bmi.bmiHeader.biWidth = kW;
  bmi.bmiHeader.biHeight = -kH;
  bmi.bmiHeader.biPlanes = 1;
  bmi.bmiHeader.biBitCount = 32;
  bmi.bmiHeader.biCompression = BI_RGB;
  void* bits = nullptr;
  HBITMAP dib = CreateDIBSection(nullptr, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
  if (!dib || !bits) {
    CHECK(false, "创建 D2D 图标测试 DIB");
    return;
  }
  HDC mem = CreateCompatibleDC(nullptr);
  HGDIOBJ old = SelectObject(mem, dib);
  {
    auto canvas = render::make_d2d_canvas(mem, kW, kH, 1.0f);
    if (canvas && canvas->valid()) {
      canvas->clear(gui::Color(255, 255, 255));
      canvas->draw_icon("M4 6h16M4 12h16M4 18h16", 50, 50, 64, gui::Color(0, 0, 0));
    }
  }
  CHECK(count_ink_dib(static_cast<const std::uint32_t*>(bits), kW, kH) > 20,
        "D2D draw_icon 真的写入像素");
  SelectObject(mem, old);
  DeleteDC(mem);
  DeleteObject(dib);
}

}  // namespace

int main() {
  CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  Gdiplus::GdiplusStartupInput input;
  ULONG_PTR token = 0;
  if (Gdiplus::GdiplusStartup(&token, &input, nullptr) != Gdiplus::Ok) {
    std::fprintf(stderr, "[FAIL] GDI+ 初始化失败\n");
    CoUninitialize();
    return 1;
  }

  test_font_table();
  const float gdi_w = test_gdi();
  const float d2d_w = test_d2d();
  test_invalid_backend();
  test_icon_gdi();
  test_icon_d2d();

  if (gdi_w > 0.0f && d2d_w > 0.0f) {
    const double ratio = static_cast<double>(d2d_w) / static_cast<double>(gdi_w);
    std::fprintf(stderr, "[info] GDI width=%.2f D2D width=%.2f ratio=%.3f\n", gdi_w, d2d_w,
                 ratio);
    CHECK(ratio > 0.5 && ratio < 2.0, "GDI / D2D 测量宽度在同一数量级（不会把中文截错）");
  }

  Gdiplus::GdiplusShutdown(token);
  CoUninitialize();
  return g_fail == 0 ? 0 : 1;
}
