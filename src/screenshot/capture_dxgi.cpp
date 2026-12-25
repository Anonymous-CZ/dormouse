// DXGI Desktop Duplication 单帧抓屏实现。
//
// COM 生命周期全部手工管理（工程惯例：不引 WRL/ATL）。每个 Release 都与一次成功的
// 获取成对出现，并且在**失败路径上也要 Release** —— 这里的失败路径有十来条，
// 漏一条就是「截图几次之后录屏软件再也拿不到帧」。
#include "screenshot/capture_dxgi.h"

#include <d3d11.h>
#include <dxgi1_2.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>  // 设备缓存（3.23.3）

namespace screenshot::dxgi {
namespace {

template <class T>
void release(T*& ptr) {
  if (ptr != nullptr) {
    ptr->Release();
    ptr = nullptr;
  }
}

std::string hr_text(HRESULT hr) {
  switch (hr) {
    case DXGI_ERROR_ACCESS_LOST:
      return "桌面复制连接丢失（切换用户 / 安全桌面 / 分辨率变更）";
    case DXGI_ERROR_ACCESS_DENIED:
      return "桌面复制被拒绝（受保护内容或权限不足）";
    case DXGI_ERROR_UNSUPPORTED:
      return "当前系统或驱动不支持桌面复制（RDP 会话、部分虚拟机）";
    case DXGI_ERROR_NOT_CURRENTLY_AVAILABLE:
      return "桌面复制已被其它程序占满（录屏 / 远程控制软件）";
    case DXGI_ERROR_SESSION_DISCONNECTED:
      return "会话已断开";
    case DXGI_ERROR_INVALID_CALL:
      return "桌面复制调用参数非法";
    case DXGI_ERROR_DEVICE_REMOVED:
      return "显卡设备已被移除";
    case DXGI_ERROR_DEVICE_RESET:
      return "显卡设备已重置";
    case E_ACCESSDENIED:
      return "访问被拒绝";
    default:
      break;
  }
  char buf[64] = {0};
  std::snprintf(buf, sizeof(buf), "0x%08lX", static_cast<unsigned long>(hr));
  return std::string("未知错误 ") + buf;
}

// ── 设备缓存（3.23.3 提速）──
//
// `D3D11CreateDevice` 本身要 50~150ms（枚举适配器、创建驱动上下文）。每次截图都重建一遍，
// 用户感知就是「按了热键要等一下才出画面」—— sniplite 的「极速」正是因为它把 GPU 状态
// 常驻在守护线程里。这里做最小化的等价处理：进程内缓存一个设备 + 上下文，失败才重建。
// 缓存由 screenshot_host::shutdown() 显式释放（不再留给进程退出时由系统回收），代价是
// 十来毫秒的显存上下文 —— 与 sniplite 提示的「常驻约 50MB 驱动内存」同一量级，截图页的
// 「极速（DXGI）」档也照实写明了这一点。
struct DeviceCache {
  ID3D11Device* dev = nullptr;
  ID3D11DeviceContext* ctx = nullptr;
};

DeviceCache& device_cache() {
  static DeviceCache cache;
  return cache;
}

std::mutex& device_mutex() {
  static std::mutex mu;
  return mu;
}

void drop_device_cache() {
  if (device_cache().ctx != nullptr) {
    device_cache().ctx->Release();
    device_cache().ctx = nullptr;
  }
  if (device_cache().dev != nullptr) {
    device_cache().dev->Release();
    device_cache().dev = nullptr;
  }
}

bool create_device(ID3D11Device** dev, ID3D11DeviceContext** ctx, std::string& reason) {
  // 特性等级交给驱动自己挑：显式传 11_1 在只支持 11_0 的机器上会返回
  // E_INVALIDARG（而不是降级），那会表现成「老机器上 DXGI 直接不可用」。
  const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1,
                                      D3D_FEATURE_LEVEL_10_0};
  const UINT level_count = static_cast<UINT>(sizeof(levels) / sizeof(levels[0]));
  const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
  HRESULT hr = ::D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, levels,
                                   level_count, D3D11_SDK_VERSION, dev, nullptr, ctx);
  if (FAILED(hr)) {
    // WARP 兜底：没有可用硬件设备的会话（某些虚拟机）里硬件路径会直接失败。
    hr = ::D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags, levels, level_count,
                             D3D11_SDK_VERSION, dev, nullptr, ctx);
  }
  if (FAILED(hr) || *dev == nullptr) {
    reason = "D3D11 设备创建失败：" + hr_text(hr);
    return false;
  }
  return true;
}

// 取（必要时创建）缓存里的设备。调用方必须持有 device_mutex()。
bool device_of(DeviceCache& cache, std::string& reason) {
  if (cache.dev != nullptr) {
    // 设备被移除 / 重置（驱动升级、TDR、切换显卡）时必须重建，否则后续调用全失败。
    if (cache.dev->GetDeviceRemovedReason() == S_OK) return true;
    drop_device_cache();
  }
  return create_device(&cache.dev, &cache.ctx, reason);
}

// ── poke 窗口：逼 DWM 呈现一帧 ──
//
// 为什么必须有它：`DuplicateOutput` 之后的头一次 `AcquireNextFrame` **经常**返回一帧
// 「没有真正呈现过」的记录（`LastPresentTime.QuadPart == 0` / `AccumulatedFrames == 0`），
// 那时帧纹理的内容是**未定义的** —— 实测在静止桌面上就是全黑。用户看到的现象正是
// 「DXGI 报告成功、耗时 125ms、截出来一片黑」。
//
// 对策照抄 sniplite 的思路：显示一个 1×1 的全透明置顶窗口，让 DWM 强制重组一帧，
// 再 AcquireNextFrame；用完立刻销毁。窗口是 WS_EX_LAYERED + alpha 0 + TRANSPARENT，
// 既不接收输入也不影响画面（它只有 1 个像素，且完全透明）。
class PokeWindow {
 public:
  PokeWindow() = default;
  ~PokeWindow() { destroy(); }
  PokeWindow(const PokeWindow&) = delete;
  PokeWindow& operator=(const PokeWindow&) = delete;

  void show(int x, int y) {
    if (hwnd_ == nullptr) {
      static const wchar_t* kClass = L"dormouse.screenshot.poke";
      static bool registered = false;
      if (!registered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = ::DefWindowProcW;
        wc.hInstance = ::GetModuleHandleW(nullptr);
        wc.lpszClassName = kClass;
        registered = ::RegisterClassExW(&wc) != 0;
      }
      if (!registered) return;
      hwnd_ = ::CreateWindowExW(WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW |
                                    WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
                                kClass, L"", WS_POPUP, x, y, 1, 1, nullptr, nullptr,
                                ::GetModuleHandleW(nullptr), nullptr);
      if (hwnd_ == nullptr) return;
      ::SetLayeredWindowAttributes(hwnd_, 0, 0, LWA_ALPHA);
    }
    ::SetWindowPos(hwnd_, HWND_TOPMOST, x, y, 1, 1, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    ::UpdateWindow(hwnd_);
    // 30ms 足够 DWM 完成一次重组；不必等满一帧（16.7ms 只是刷新率，不是合成完成信号）。
    ::Sleep(30);
  }

  void destroy() {
    if (hwnd_ != nullptr) {
      ::DestroyWindow(hwnd_);
      hwnd_ = nullptr;
    }
  }

 private:
  HWND hwnd_ = nullptr;
};

// 抓到的这一帧是不是「真实呈现过」的帧。
//
// 两个信号都要看：`LastPresentTime` 非 0 说明桌面真的更新过；`AccumulatedFrames` 说明
// 这一帧累积了多少次更新。只看前者会在某些驱动上误判（时间戳有值但纹理仍空），
// 只看后者在「刚创建复制对象」时恒为 0 —— 二者取或再配合像素校验（见 has_visible_pixels）。
bool frame_is_real(const DXGI_OUTDUPL_FRAME_INFO& info) {
  return info.LastPresentTime.QuadPart != 0 || info.AccumulatedFrames > 0;
}

// 回读结果的全黑校验：等距抽样 4096 个像素，全 0 就判黑。
//
// 这是最后一道闸 —— 即使拿到了「看似真实」的帧，仍有驱动会在抑制窗口/受保护内容下
// 返回全黑纹理。宁可回退 GDI（慢 20ms）也不能给用户一张黑图，更不能把「黑图」
// 当成「抓到了」静默返回（截图页的诊断行会写明真因）。
bool has_visible_pixels(const uint8_t* bits, int pitch, int w, int h) {
  if (bits == nullptr || pitch <= 0 || w <= 0 || h <= 0) return false;
  const int step_x = std::max(w / 64, 1);
  const int step_y = std::max(h / 64, 1);
  for (int y = 0; y < h; y += step_y) {
    const uint8_t* row = bits + static_cast<std::size_t>(y) * static_cast<std::size_t>(pitch);
    for (int x = 0; x < w; x += step_x) {
      if (row[x * 4] != 0 || row[x * 4 + 1] != 0 || row[x * 4 + 2] != 0) return true;
    }
  }
  return false;
}

int monitor_index_of(const std::vector<RECT>& monitors, const RECT& rc) {
  for (std::size_t i = 0; i < monitors.size(); ++i) {
    if (::EqualRect(&monitors[i], &rc)) return static_cast<int>(i);
  }
  return -1;
}

// 抓一个输出。返回 true 表示这一块已经写进 dst。
bool grab_output(ID3D11Device* device, ID3D11DeviceContext* context, IDXGIOutput* output,
                 const RECT& virt, uint8_t* dst, int dst_pitch, const std::vector<RECT>& monitors,
                 std::vector<bool>& done, std::string& last_error, PokeWindow* poke) {
  DXGI_OUTPUT_DESC od{};
  if (FAILED(output->GetDesc(&od))) return false;
  if (!od.AttachedToDesktop) return false;

  const int idx = monitor_index_of(monitors, od.DesktopCoordinates);
  if (idx < 0) return false;

  if (od.Rotation != DXGI_MODE_ROTATION_IDENTITY) {
    last_error = "显示器旋转方向不为 0°，DXGI 路径不支持";
    return false;
  }

  IDXGIOutput1* output1 = nullptr;
  if (FAILED(output->QueryInterface(__uuidof(IDXGIOutput1), reinterpret_cast<void**>(&output1))) ||
      output1 == nullptr) {
    last_error = "获取 IDXGIOutput1 失败（DXGI 版本过旧）";
    return false;
  }

  IDXGIOutputDuplication* dup = nullptr;
  HRESULT hr = output1->DuplicateOutput(device, &dup);
  output1->Release();
  output1 = nullptr;
  if (FAILED(hr) || dup == nullptr) {
    last_error = "DuplicateOutput 失败：" + hr_text(hr);
    return false;
  }

  DXGI_OUTDUPL_FRAME_INFO info{};
  IDXGIResource* resource = nullptr;
  hr = dup->AcquireNextFrame(120, &info, &resource);
  // 第一帧经常是「占位帧」（见 frame_is_real 的说明）：那次拿到的纹理是全黑的。
  // 拿到占位帧 / 超时就用 poke 窗口逼 DWM 呈现一帧，再取一次。
  if ((SUCCEEDED(hr) && !frame_is_real(info)) || hr == DXGI_ERROR_WAIT_TIMEOUT) {
    if (SUCCEEDED(hr) && resource != nullptr) {
      // 占位帧也要先还回去，否则下一次 AcquireNextFrame 会返回 DXGI_ERROR_INVALID_CALL。
      dup->ReleaseFrame();
      resource->Release();
      resource = nullptr;
    }
    if (poke != nullptr) {
      poke->show(od.DesktopCoordinates.left, od.DesktopCoordinates.top);
    }
    // 催帧之后给 250ms：DWM 合成 + 一次 Present 的实测上限在 100ms 内，
    // 头一次只给 120ms 是因为「有帧就直接用」是常态（静止桌面才需要走 poke）。
    hr = dup->AcquireNextFrame(250, &info, &resource);
  }
  if (poke != nullptr) poke->destroy();

  if (FAILED(hr) || resource == nullptr) {
    last_error = (hr == DXGI_ERROR_WAIT_TIMEOUT) ? "桌面复制超时（画面长时间无变化）"
                                                 : ("AcquireNextFrame 失败：" + hr_text(hr));
    release(dup);
    return false;
  }

  ID3D11Texture2D* texture = nullptr;
  hr = resource->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&texture));
  resource->Release();
  resource = nullptr;
  if (FAILED(hr) || texture == nullptr) {
    last_error = "帧资源不是 D3D11 纹理";
    dup->ReleaseFrame();
    release(dup);
    return false;
  }

  D3D11_TEXTURE2D_DESC desc{};
  texture->GetDesc(&desc);
  D3D11_TEXTURE2D_DESC staging_desc = desc;
  staging_desc.Usage = D3D11_USAGE_STAGING;
  staging_desc.BindFlags = 0;
  staging_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  staging_desc.MiscFlags = 0;

  ID3D11Texture2D* staging = nullptr;
  hr = device->CreateTexture2D(&staging_desc, nullptr, &staging);
  if (FAILED(hr) || staging == nullptr) {
    last_error = "创建回读纹理失败：" + hr_text(hr);
    texture->Release();
    dup->ReleaseFrame();
    release(dup);
    return false;
  }

  context->CopyResource(staging, texture);
  texture->Release();
  texture = nullptr;

  bool ok = false;
  D3D11_MAPPED_SUBRESOURCE mapped{};
  hr = context->Map(staging, 0, D3D11_MAP_READ, 0, &mapped);
  if (SUCCEEDED(hr)) {
    const RECT& rc = od.DesktopCoordinates;
    const int width = static_cast<int>(rc.right - rc.left);
    const int height = static_cast<int>(rc.bottom - rc.top);
    const int copy_w = std::min(width, static_cast<int>(desc.Width));
    const int copy_h = std::min(height, static_cast<int>(desc.Height));
    const int dst_x = static_cast<int>(rc.left - virt.left);
    const int dst_y = static_cast<int>(rc.top - virt.top);
    for (int y = 0; y < copy_h; ++y) {
      auto* dst_row = dst + static_cast<std::size_t>(dst_y + y) * static_cast<std::size_t>(dst_pitch) +
                      static_cast<std::size_t>(dst_x) * 4u;
      const auto* src_row =
          static_cast<const uint8_t*>(mapped.pData) + static_cast<std::size_t>(y) * mapped.RowPitch;
      std::memcpy(dst_row, src_row, static_cast<std::size_t>(copy_w) * 4u);
    }
    context->Unmap(staging, 0);
    // 最后一道闸：像素级校验。即便帧信息看着是真的，仍有驱动在受保护内容 / 独占全屏 /
    // 抑制窗口存在时返回全黑纹理 —— 那种情况**必须**判失败交给 GDI，不能当成功返回。
    const uint8_t* dst_region = dst +
                                static_cast<std::size_t>(dst_y) * static_cast<std::size_t>(dst_pitch) +
                                static_cast<std::size_t>(dst_x) * 4u;
    if (has_visible_pixels(dst_region, dst_pitch, copy_w, copy_h)) {
      done[static_cast<std::size_t>(idx)] = true;
      ok = true;
    } else {
      last_error = "DXGI 抓到全黑画面（桌面未呈现新帧，或被受保护内容 / 独占全屏遮挡）";
      // 把这块清回 0，让调用方用 GDI 补齐时从确定的状态开始。
      for (int y = 0; y < copy_h; ++y) {
        std::memset(dst + static_cast<std::size_t>(dst_y + y) * static_cast<std::size_t>(dst_pitch) +
                        static_cast<std::size_t>(dst_x) * 4u,
                    0, static_cast<std::size_t>(copy_w) * 4u);
      }
    }
  } else {
    last_error = "回读纹理映射失败：" + hr_text(hr);
  }

  staging->Release();
  dup->ReleaseFrame();
  release(dup);
  return ok;
}

}  // namespace

bool available(std::string& reason) {
  reason.clear();
  IDXGIFactory1* factory = nullptr;
  HRESULT hr = ::CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory));
  if (FAILED(hr) || factory == nullptr) {
    reason = "创建 DXGI 工厂失败：" + hr_text(hr);
    return false;
  }
  factory->Release();

  // 复用缓存设备：探测与真正的抓屏用同一台设备，避免「探测通过、抓屏却要再等一次创建」。
  std::lock_guard<std::mutex> lock(device_mutex());
  return device_of(device_cache(), reason);
}

bool capture(const RECT& virt, uint8_t* dst, int dst_pitch, const std::vector<RECT>& monitors,
             std::vector<bool>& done, std::string& error) {
  done.assign(monitors.size(), false);
  error.clear();
  if (dst == nullptr || dst_pitch <= 0 || monitors.empty()) {
    error = "DXGI 抓屏参数非法";
    return false;
  }

  IDXGIFactory1* factory = nullptr;
  HRESULT hr = ::CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory));
  if (FAILED(hr) || factory == nullptr) {
    error = "创建 DXGI 工厂失败：" + hr_text(hr);
    return false;
  }

  // 用缓存设备（见 DeviceCache 的说明）：省掉每次截图 50~150ms 的创建开销。
  std::lock_guard<std::mutex> lock(device_mutex());
  if (!device_of(device_cache(), error)) {
    factory->Release();
    return false;
  }
  ID3D11Device* device = device_cache().dev;
  ID3D11DeviceContext* context = device_cache().ctx;

  int captured = 0;
  std::string last_error;
  // 整个调用共用一个 poke 窗口（每个输出各建一个没有意义：同一时刻只需要一次呈现）。
  PokeWindow poke;
  for (UINT ai = 0;; ++ai) {
    IDXGIAdapter1* adapter = nullptr;
    if (factory->EnumAdapters1(ai, &adapter) == DXGI_ERROR_NOT_FOUND) break;
    if (adapter == nullptr) break;

    for (UINT oi = 0;; ++oi) {
      IDXGIOutput* output = nullptr;
      if (adapter->EnumOutputs(oi, &output) == DXGI_ERROR_NOT_FOUND) break;
      if (output == nullptr) break;
      if (grab_output(device, context, output, virt, dst, dst_pitch, monitors, done, last_error,
                      &poke)) {
        ++captured;
      }
      output->Release();
    }
    adapter->Release();
  }

  // 设备**不释放**（缓存复用）；只在设备真的坏了时由 device_of 下次重建。
  factory->Release();

  if (captured == 0) {
    error = last_error.empty() ? "没有可复制的桌面输出" : last_error;
    return false;
  }
  // 部分成功：未抓到的块由调用方用 GDI 补齐，这里把真因带出去（截图页会显示）。
  if (captured < static_cast<int>(monitors.size())) {
    error = last_error.empty() ? "部分显示器无法用 DXGI 复制" : last_error;
  }
  return true;
}

void shutdown() {
  std::lock_guard<std::mutex> lock(device_mutex());
  drop_device_cache();
}

}  // namespace screenshot::dxgi
