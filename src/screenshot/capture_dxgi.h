// DXGI Desktop Duplication 单帧抓屏（3.23.0）。
//
// 只在 capture::take(backend="dxgi") 里被调用；失败一律回退 GDI，因此本文件的定位是
// **可选增强**而不是主链路 —— 任何一行写崩了都不该让截图功能不可用。
//
// 为什么用「每次抓帧现建 DuplicateOutput」而不是长驻一个 duplication：
//   · 长驻的 duplication 会持续占着输出（OBS / 录屏软件 / 远程桌面会因此拿不到帧，
//     反过来它们先占了这里也会失败），而截图是**低频**操作，每帧几百毫秒的建立成本
//     完全可以接受；
//   · 长驻还要处理 DXGI_ERROR_ACCESS_LOST 的重建、显示器热插拔、设备移除……
//     这些状态机在没有常驻线程的前提下只会变成「第二次截图黑屏」这类偶发缺陷。
// 代价是「连续截两张」时第二张可能因前一帧的 duplication 尚未完全释放而超时 ——
// 调用方拿到错误后会回退 GDI，用户看到的结果仍然正确。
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

namespace screenshot::dxgi {

// 后端是否可用（工厂 + D3D11 设备都能建）。reason 在失败时填真因。
// 刻意只探测「能不能建」，不探测「能否复制」——后者只有真正 DuplicateOutput 才知道，
// 而那是抓帧路径的事；截图页拿这个结果决定「DXGI 选项是否可点」。
bool available(std::string& reason);

// 抓一次全屏：逐输出 DuplicateOutput → AcquireNextFrame → CopyResource 到 staging → Map。
//   dst       虚屏大小、自顶向下、32bpp BGRA 的目标缓冲
//   dst_pitch 目标行距（字节）
//   monitors  虚屏坐标下的显示器矩形（与 capture::take 的 tile 同序）
//   done      输出参数：done[i] 表示第 i 块显示器已被本函数写入
// 至少抓到一块才算成功；失败时 error 填**真因**（RDP、旋转、被占用、超时……），
// 由调用方原样透出到截图页诊断行。
bool capture(const RECT& virt, uint8_t* dst, int dst_pitch, const std::vector<RECT>& monitors,
             std::vector<bool>& done, std::string& error);

// 只回收空闲设备与上下文，遇到正在探测或抓屏的线程直接跳过。
void release_if_idle();

// 释放进程内缓存的 D3D11 设备与上下文（退出清理时由 screenshot_host::shutdown 调用）。
// 幂等；调用后下一次 capture() 会重新创建设备。
void shutdown();

}  // namespace screenshot::dxgi
