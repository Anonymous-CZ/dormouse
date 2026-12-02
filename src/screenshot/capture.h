// 抓屏（3.23.0）：把「整个虚屏」抓成一块 32bpp BGRA 的 DIB。
//
// 为什么是「一次抓整个虚屏」而不是「按需抓选区」：
//   · 覆盖层必须在**用户开始拖拽之前**就知道每个像素是什么颜色（暗幕之外要露出原图、
//     放大镜要即时取色、标注要基于原图实时预览），逐次按需抓会引入可见延迟；
//   · 抓一次 4K 双屏约 25MB、GDI 路径耗时 20~60ms，单次截图完全可以接受；
//   · 反过来，如果等拖完再抓，覆盖层窗口自己会出现在截图里（它的暗幕盖住了桌面）——
//     那正是 sniplite 用 1×1 poke 窗口 + DeferWindowPos 精心规避的问题。
//     本模块的约定是：**调用方在显示任何覆盖层窗口之前调用 take()**。
//
// 两条后端（与 sniplite 的 capture=dxgi|gdi 同语义）：
//   · gdi：GetDC(NULL) + 逐显示器 BitBlt(SRCCOPY|CAPTUREBLT) 拼进虚屏 DIB。
//     CAPTUREBLT 是必须的 —— 少了它抓不到分层窗口（很多播放器、Discord 覆盖层）与
//     带 alpha 的窗口，用户会看到一片黑。
//   · dxgi：逐输出 IDXGIOutputDuplication 单帧拷贝（源文件 capture_dxgi.cpp）。
//     RDP 会话、混合显卡、受保护内容、显示器旋转方向不为 0 时它必然失败 —— 这些情况
//     一律回退 GDI，并把**真因**写进 Snapshot::backend_error，由截图页原样展示。
//     不静默降级：用户选 DXGI 却拿到 GDI 结果时，必须能看见为什么。
//
// 坐标系：全部是虚屏**物理像素**（PerMonitorV2 清单下 GetDC(NULL) 的坐标系），
// 原点 = 主屏左上角，副屏在主屏左侧时 x 为负。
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

namespace screenshot {

// 一块显示器在虚屏里的位置。bits 指向 Snapshot 的 DIB 内部（不单独分配）。
struct MonitorTile {
  RECT rc{};          // 虚屏坐标（物理像素）
  int pitch = 0;      // 行字节数（= 整块 DIB 的 pitch）
  uint8_t* bits = nullptr;  // 该屏左上角像素
  float scale = 1.0f;       // dpi / 96（覆盖层 UI 尺寸用）
  bool from_dxgi = false;   // 这一块是否由 DXGI 抓到
  std::wstring device;      // "\\.\DISPLAY1"（诊断行展示用）
};

// 一次抓屏的完整产物。**必须在 GDI+ 绘制之前抓、在覆盖层销毁之后释放**。
struct Snapshot {
  int vx = 0;
  int vy = 0;
  int vw = 0;
  int vh = 0;
  bool valid = false;
  bool from_dxgi = false;       // 全部块都来自 DXGI 才是 true
  bool gaps = false;            // 虚屏有显示器覆盖不到的空洞（异形多屏布局）
  int64_t grab_ms = 0;
  std::string backend_error;    // 回退 / 失败的**真因**（成功且未回退时为空）
  std::vector<MonitorTile> tiles;

  HBITMAP dib = nullptr;        // CreateDIBSection 的位图（32bpp、自顶向下）
  HDC mem_dc = nullptr;         // 已选入 dib 的内存 DC（覆盖层可直接 BitBlt）
  HGDIOBJ old_dib = nullptr;    // 建 DC 时被 SelectObject 换下的原句柄（释放时换回）
  uint8_t* bits = nullptr;      // DIB 像素首字节
  int pitch = 0;                // DIB 行字节数

  RECT rect() const { return RECT{vx, vy, vx + vw, vy + vh}; }
  bool empty() const { return !valid || vw <= 0 || vh <= 0 || bits == nullptr; }
};

// 抓一次全屏。backend 取 "gdi" | "dxgi"（其它值按 gdi 处理）。
// 失败（枚举不到显示器 / 建不出 DIB）返回 false 并填 error；成功时 out.valid == true，
// 且 out.backend_error 可能非空（表示「你要的 DXGI 没成，已回退 GDI」，这是成功路径）。
bool take(const std::string& backend, Snapshot& out, std::string& error);

// 释放 DIB 与内存 DC。幂等。
void free_snapshot(Snapshot& s);

// 取虚屏坐标 (x, y) 处的像素，返回 0x00RRGGBB（越界返回 0）。
// 放大镜取色与「光标下颜色」都用它，O(1)。
uint32_t pixel_at(const Snapshot& s, int x, int y);

// 把虚屏坐标 rect 拷进 dst（BGRA，自顶向下，行距 dst_pitch）。超界部分按 0 填充。
// 用于「选区 → 输出位图」「贴图窗口持有的一份副本」。
void copy_rect(const Snapshot& s, const RECT& r, void* dst, int dst_pitch);

// 当前虚屏矩形（物理像素）。覆盖层建窗用它定位置。
RECT virtual_rect();

// 枚举显示器的物理像素矩形（与 MonitorTile 同序，便于诊断与测试）。
bool monitor_rects(std::vector<RECT>& out);

// 抓屏后端是否可用（只做一次轻量探测，不抓帧）：DXGI 工厂能建、D3D11 设备能建。
// 截图页的「极速（DXGI）」选项据此给出「不可用 + 真因」，而不是让用户点了才发现。
bool dxgi_available(std::string& reason);

// 清掉「DXGI 失败冷却」（DXGI 失败一次后会冷却 10 分钟、期间直接走 GDI，见 capture.cpp）。
// 用户在截图页手动选「极速（DXGI）」或点重新探测时调用 —— 那是明确的「再试一次」意图。
void clear_dxgi_cooldown();

}  // namespace screenshot
