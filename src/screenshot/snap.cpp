// 元素识别实现。踩坑点都写在这里，头文件只有契约。
#include "screenshot/snap.h"

// objbase.h 必须在 uiautomation.h 之前：WIN32_LEAN_AND_MEAN 下 windows.h 不拉 ole2/
// objbase，而 UIAutomationCore.h 里的 `interface`/IUnknown 声明依赖它 —— 缺了会得到
// 一屏「缺少类型说明符」而不是「头文件没包含」这种能看懂的报错。
#include <objbase.h>

#include <dwmapi.h>
#include <uiautomation.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>

namespace screenshot::snap {
namespace {

int64_t now_ms() { return static_cast<int64_t>(::GetTickCount64()); }

int64_t area_of(const RECT& r) {
  const int64_t w = static_cast<int64_t>(r.right) - r.left;
  const int64_t h = static_cast<int64_t>(r.bottom) - r.top;
  return (w > 0 && h > 0) ? w * h : 0;
}

// 窗口矩形优先用 DWM 的**扩展边框**：GetWindowRect 在 Win10/11 上包含不可见的
// 调整边框与投影（单边可差 7~8px），截图选区框会比用户看到的窗口大一圈。
bool window_rect(HWND hwnd, RECT& out) {
  RECT dwm{};
  if (SUCCEEDED(::DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &dwm, sizeof(dwm))) &&
      dwm.right > dwm.left && dwm.bottom > dwm.top) {
    out = dwm;
    return true;
  }
  RECT wr{};
  if (!::GetWindowRect(hwnd, &wr)) return false;
  if (wr.right <= wr.left || wr.bottom <= wr.top) return false;
  out = wr;
  return true;
}

// 是否值得作为候选：
//   · 排除覆盖层自己（否则永远只选中「整个虚屏」）；
//   · 不可见 / 最小化的窗口不算（IsWindowVisible 对最小化仍为真，必须单独判）；
//   · **cloaked 判定不能省**：UWP 应用（邮件、Store、设置）关闭后窗口仍然可见地挂在
//     桌面之外，IsWindowVisible 为 TRUE、矩形也有效，会抢走光标下的真实目标。
bool usable(HWND hwnd, HWND exclude, RECT& rc) {
  if (hwnd == nullptr || hwnd == exclude) return false;
  if (!::IsWindowVisible(hwnd)) return false;
  if (::IsIconic(hwnd)) return false;
  if (!window_rect(hwnd, rc)) return false;
  BOOL cloaked = FALSE;
  if (SUCCEEDED(::DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) &&
      cloaked != FALSE) {
    return false;
  }
  return true;
}

std::wstring window_title(HWND hwnd) {
  const int len = ::GetWindowTextLengthW(hwnd);
  if (len <= 0) return std::wstring();
  std::wstring text(static_cast<std::size_t>(len) + 1, L'\0');
  const int got = ::GetWindowTextW(hwnd, text.data(), len + 1);
  if (got <= 0) return std::wstring();
  text.resize(static_cast<std::size_t>(got));
  return text;
}

std::wstring window_class(HWND hwnd) {
  wchar_t buf[256] = {0};
  const int got = ::GetClassNameW(hwnd, buf, static_cast<int>(sizeof(buf) / sizeof(buf[0])));
  if (got <= 0) return std::wstring();
  return std::wstring(buf, static_cast<std::size_t>(got));
}

void push_unique(std::vector<Candidate>& out, const Candidate& c) {
  if (c.rc.right <= c.rc.left || c.rc.bottom <= c.rc.top) return;
  for (const Candidate& e : out) {
    if (::EqualRect(&e.rc, &c.rc) && e.from_uia == c.from_uia) return;
  }
  out.push_back(c);
}

// 光标下**真正**的顶层窗口。
//
// 为什么不能用 WindowFromPoint：覆盖层是一块铺满整个虚屏的置顶窗口，`WindowFromPoint`
// 在它显示期间**永远返回它自己**（3.23.0 的实现就是这样，于是 usable() 把它排除掉之后
// 拿不到任何候选 —— 表现为「元素识别三个档位全都不生效」）。
//
// 改用 EnumWindows 按 z 序从上往下找第一个「可见、非最小化、非 cloaked、矩形包含该点、
// 且不属于本进程」的顶层窗口：
//   · 跳过本进程是必须的 —— 覆盖层、贴图窗口、托盘占用提示都是置顶浮层，不跳会被它们抢走；
//   · 也不需要临时隐藏覆盖层（那会闪一下，而且在拖拽/截图过程中根本没法隐藏）。
struct TopHitCtx {
  POINT pt{};
  HWND exclude = nullptr;
  DWORD self_pid = 0;
  HWND found = nullptr;
};

BOOL CALLBACK enum_top_window(HWND hwnd, LPARAM lp) {
  auto* ctx = reinterpret_cast<TopHitCtx*>(lp);
  if (hwnd == ctx->exclude) return TRUE;  // 覆盖层自己
  DWORD pid = 0;
  ::GetWindowThreadProcessId(hwnd, &pid);
  if (pid == ctx->self_pid) return TRUE;  // 本进程的其它浮层
  RECT rc{};
  if (!usable(hwnd, ctx->exclude, rc)) return TRUE;
  if (!::PtInRect(&rc, ctx->pt)) return TRUE;
  ctx->found = hwnd;
  return FALSE;  // EnumWindows 按 z 序自上而下，第一个命中的就是最上层
}

HWND top_window_at(POINT pt, HWND exclude) {
  TopHitCtx ctx;
  ctx.pt = pt;
  ctx.exclude = exclude;
  ctx.self_pid = ::GetCurrentProcessId();
  ::EnumWindows(enum_top_window, reinterpret_cast<LPARAM>(&ctx));
  return ctx.found;
}

// ChildWindowFromPointEx 需要**父窗口客户区坐标**，而输入是屏幕坐标 —— 必须
// MapWindowPoints 逐层换算。直接用屏幕坐标调它会永远返回 NULL（表现为「控件档和整窗档
// 结果完全一样」）。
std::vector<Candidate> child_chain(HWND root, POINT pt, HWND exclude, int max_depth) {
  std::vector<Candidate> out;
  HWND current = root;
  POINT p = pt;  // 初始为屏幕坐标
  for (int depth = 0; depth < max_depth; ++depth) {
    HWND child = ::ChildWindowFromPointEx(current, p, CWP_SKIPINVISIBLE | CWP_SKIPTRANSPARENT);
    if (child == nullptr || child == current) break;

    RECT rc{};
    if (usable(child, exclude, rc)) {
      Candidate c;
      c.rc = rc;
      c.title = window_title(child);
      c.cls = window_class(child);
      push_unique(out, c);
    }
    // 把点换算到 child 的客户区坐标，供下一层使用。
    POINT next = pt;
    if (!::MapWindowPoints(nullptr, child, &next, 1)) break;
    p = next;
    current = child;
  }
  return out;
}

// UIA 链：从光标下的元素一路向上取包围盒（最多 8 层）。
// 只在 Elements 档调用；调用方（Daemon）在自己的线程里，且该线程已 CoInitializeEx(MTA)。
std::vector<Candidate> uia_chain(POINT pt, HWND root, int budget_ms, int64_t started) {
  std::vector<Candidate> out;
  IUIAutomation* uia = nullptr;
  HRESULT hr = ::CoCreateInstance(__uuidof(CUIAutomation), nullptr, CLSCTX_INPROC_SERVER,
                                  __uuidof(IUIAutomation), reinterpret_cast<void**>(&uia));
  if (FAILED(hr) || uia == nullptr) return out;

  // 向上取祖先必须经 TreeWalker：IUIAutomationElement 自身没有 GetParentElement
  // （它只有 GetCurrentPropertyValue / FindAll 那一套，父链导航被刻意放进了 walker）。
  IUIAutomationTreeWalker* walker = nullptr;
  if (FAILED(uia->get_ControlViewWalker(&walker)) || walker == nullptr) {
    uia->Release();
    return out;
  }

  IUIAutomationElement* cur = nullptr;
  // **优先从 HWND 进树**（ElementFromHandle），而不是 ElementFromPoint：
  // 后者在覆盖层显示期间命中的是覆盖层自己那个元素（它同样是 UIA 树里的一个 HWND 元素），
  // 于是「元素」档给出的永远是整块虚屏 —— 与「整窗 / 控件」看起来毫无区别。
  // 我们已经用 EnumWindows 找到了真正的目标窗口，从这里进树拿到的才是用户想选的东西。
  bool entered = false;
  if (root != nullptr) {
    entered = SUCCEEDED(uia->ElementFromHandle(root, &cur)) && cur != nullptr;
  }
  if (!entered) {
    entered = SUCCEEDED(uia->ElementFromPoint(pt, &cur)) && cur != nullptr;
  }
  if (entered) {
    for (int depth = 0; depth < 8 && cur != nullptr; ++depth) {
      RECT rc{};
      if (SUCCEEDED(cur->get_CurrentBoundingRectangle(&rc))) {
        BOOL offscreen = FALSE;
        cur->get_CurrentIsOffscreen(&offscreen);
        if (offscreen == FALSE && rc.right > rc.left && rc.bottom > rc.top) {
          Candidate c;
          c.rc = rc;
          c.from_uia = true;
          c.cls = L"uia";
          BSTR name = nullptr;
          if (SUCCEEDED(cur->get_CurrentName(&name)) && name != nullptr) {
            c.title.assign(name, ::SysStringLen(name));
            ::SysFreeString(name);
          }
          push_unique(out, c);
        }
      }
      if (budget_ms > 0 && now_ms() - started > budget_ms) break;
      IUIAutomationElement* parent = nullptr;
      if (FAILED(walker->GetParentElement(cur, &parent)) || parent == nullptr) {
        cur->Release();
        cur = nullptr;
        break;
      }
      cur->Release();
      cur = parent;
    }
    if (cur != nullptr) cur->Release();
  }
  walker->Release();
  uia->Release();
  return out;
}

}  // namespace

std::vector<Candidate> chain_at(POINT pt, Level level, int budget_ms, HWND exclude) {
  const int64_t started = now_ms();
  std::vector<Candidate> out;

  // 注意：不能用 WindowFromPoint（覆盖层显示期间它永远返回覆盖层自己），
  // 见 top_window_at 的说明。
  HWND root = top_window_at(pt, exclude);
  if (root == nullptr) return out;

  RECT rc{};
  if (usable(root, exclude, rc)) {
    Candidate top;
    top.rc = rc;
    top.title = window_title(root);
    top.cls = window_class(root);
    push_unique(out, top);
  }

  if (level != Level::Windows) {
    // 子窗口链挂在**顶层窗口**上而不是 WindowFromPoint 的结果上：后者可能已经是
    // 第 N 层子窗口，从它往下走会漏掉中间层，滚轮切换就只剩「整窗 / 最内层」两档。
    for (const Candidate& c : child_chain(root, pt, exclude, 12)) push_unique(out, c);
  }

  if (level == Level::Elements) {
    const int remaining = (budget_ms > 0) ? static_cast<int>(budget_ms - (now_ms() - started)) : 0;
    if (budget_ms <= 0 || remaining > 0) {
      for (const Candidate& c : uia_chain(pt, root, remaining, now_ms())) push_unique(out, c);
    }
  }

  // 从大到小排序：索引 0 永远是整个窗口。面积相同时保持 Win32 结果在前
  // （UIA 的矩形常常与子窗口完全一致，稳定排序让滚轮手感不抖）。
  std::stable_sort(out.begin(), out.end(), [](const Candidate& a, const Candidate& b) {
    return area_of(a.rc) > area_of(b.rc);
  });
  return out;
}

// ───────────────────────── Daemon ─────────────────────────

struct Daemon::Impl {
  std::thread thread;
  std::mutex mu;
  std::condition_variable cv;
  bool stop = false;
  bool pending = false;
  bool running = false;
  POINT pt{};
  Level level = Level::Elements;
  HWND exclude = nullptr;
  HWND notify = nullptr;
  UINT msg = 0;
  std::vector<Candidate> result;
  bool has_result = false;
};

Daemon::~Daemon() { stop(); }

void Daemon::start(HWND notify, UINT msg_ready) {
  if (impl_ == nullptr) impl_ = new Impl();
  if (impl_->running) {
    std::lock_guard<std::mutex> lock(impl_->mu);
    impl_->notify = notify;
    impl_->msg = msg_ready;
    return;
  }
  {
    std::lock_guard<std::mutex> lock(impl_->mu);
    impl_->notify = notify;
    impl_->msg = msg_ready;
    impl_->stop = false;
    impl_->pending = false;
    impl_->running = true;
  }
  impl_->thread = std::thread([this]() { run(); });
}

void Daemon::stop() {
  if (impl_ == nullptr) return;
  {
    std::lock_guard<std::mutex> lock(impl_->mu);
    if (!impl_->running) {
      // 没有线程在跑也要清掉窗口句柄：下一轮 start 会用新的 HWND。
      impl_->notify = nullptr;
      impl_->msg = 0;
      return;
    }
    impl_->stop = true;
  }
  impl_->cv.notify_all();
  if (impl_->thread.joinable()) impl_->thread.join();
  {
    std::lock_guard<std::mutex> lock(impl_->mu);
    impl_->running = false;
    impl_->pending = false;
    impl_->has_result = false;
    impl_->result.clear();
    impl_->notify = nullptr;
    impl_->msg = 0;
  }
  delete impl_;
  impl_ = nullptr;
}

bool Daemon::running() const { return impl_ != nullptr && impl_->running; }

void Daemon::request(POINT pt, Level level, HWND exclude) {
  if (impl_ == nullptr || !impl_->running) return;
  {
    std::lock_guard<std::mutex> lock(impl_->mu);
    // 覆盖写而不是排队：只关心「最新光标位置」，中间位置的结果没有意义。
    impl_->pt = pt;
    impl_->level = level;
    impl_->exclude = exclude;
    impl_->pending = true;
  }
  impl_->cv.notify_one();
}

bool Daemon::take(std::vector<Candidate>& out) {
  if (impl_ == nullptr) return false;
  std::lock_guard<std::mutex> lock(impl_->mu);
  if (!impl_->has_result) return false;
  out = impl_->result;
  impl_->has_result = false;
  return true;
}

void Daemon::run() {
  // UIA 是 COM 组件，线程必须自己初始化。MTA 是有意的：覆盖层的 UI 线程是 STA，
  // 在 STA 上等跨进程调用会把整条消息队列卡住（正是「鼠标一动就卡」的成因）。
  const HRESULT co = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);

  for (;;) {
    POINT pt{};
    Level level = Level::Elements;
    HWND exclude = nullptr;
    HWND notify = nullptr;
    UINT msg = 0;
    {
      std::unique_lock<std::mutex> lock(impl_->mu);
      impl_->cv.wait(lock, [this]() { return impl_->stop || impl_->pending; });
      if (impl_->stop) break;
      impl_->pending = false;
      pt = impl_->pt;
      level = impl_->level;
      exclude = impl_->exclude;
      notify = impl_->notify;
      msg = impl_->msg;
    }

    std::vector<Candidate> chain = chain_at(pt, level, 150, exclude);

    {
      std::lock_guard<std::mutex> lock(impl_->mu);
      impl_->result = std::move(chain);
      impl_->has_result = true;
      notify = impl_->notify;
      msg = impl_->msg;
    }
    if (notify != nullptr && msg != 0) ::PostMessageW(notify, msg, 0, 0);
  }

  if (SUCCEEDED(co)) ::CoUninitialize();
}

}  // namespace screenshot::snap
