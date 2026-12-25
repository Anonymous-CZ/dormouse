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
#include <cstdio>
#include <mutex>
#include <stop_token>
#include <thread>

#include "gui/debug_log.h"

namespace screenshot::snap {
namespace {

int64_t now_ms() { return static_cast<int64_t>(::GetTickCount64()); }

// 创建一份配置好硬超时的 UIA 实例。3.40.10：Daemon 线程整场会话复用同一份，不再每个
// 鼠标移动请求都 CoCreateInstance 一次（一次会话里几十次，跨进程 provider 的创建/销毁
// 本身也是 CPU 与瞬时内存的浪费）。只在创建它的线程（MTA）里使用。
IUIAutomation* create_uia() {
  IUIAutomation* uia = nullptr;
  HRESULT hr = ::CoCreateInstance(__uuidof(CUIAutomation), nullptr, CLSCTX_INPROC_SERVER,
                                 __uuidof(IUIAutomation), reinterpret_cast<void**>(&uia));
  if (FAILED(hr) || uia == nullptr) return nullptr;
  // UIA2 硬超时（3.35.6）：无响应目标 40ms 连接 / 60ms 事务即放弃，防止识别线程被
  // 跨进程调用永久挂住（Tools3000 同款）。Daemon 另有 150ms 总预算，这是纵深防御。
  IUIAutomation2* uia2 = nullptr;
  if (SUCCEEDED(uia->QueryInterface(__uuidof(IUIAutomation2),
                                    reinterpret_cast<void**>(&uia2))) &&
      uia2 != nullptr) {
    uia2->put_ConnectionTimeout(40);
    uia2->put_TransactionTimeout(60);
    uia2->Release();
  }
  return uia;
}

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

// 递归深度 / 每层子节点上限（3.35.6）：UIA 是跨进程调用，目标应用卡住时单次查询可能
// 阻塞几十到几百毫秒，向下递归必须三重有界 —— 深度、子节点数、时间预算（后者由调用方
// 传入 deadline）。Tools3000 的 WindowElementDetector 用同款上限（kMaxUiaChildrenPerNode）。
constexpr int kUiaMaxDepth = 6;
constexpr int kUiaMaxChildren = 24;

// 矩形是否包含该点（2px 容差）：DWM 扩展边框与 UIA 包围盒常有 1~2px 出入，
// 严格 contains 会让「光标点在窗口最边上」整棵子树被剪掉、退回整窗。
bool rect_contains_tol(const RECT& r, POINT pt) {
  return pt.x >= r.left - 2 && pt.x < r.right + 2 && pt.y >= r.top - 2 && pt.y < r.bottom + 2;
}

// 包围盒：优先读缓存（CacheRequest 里 AddProperty 过），失败回退实时查询。
// 3.35.8：**缓存返回空矩形也要回退**。Chromium 的 provider 对 「cache 里没有这个
// 属性」的元素会返回成功 + 全 0 矩形，只看 HRESULT 会把整棵子树当成「不含光标」剪掉。
RECT uia_bounds(IUIAutomationElement* el) {
  RECT rc{};
  if (el == nullptr) return rc;
  if (SUCCEEDED(el->get_CachedBoundingRectangle(&rc)) && rc.right > rc.left &&
      rc.bottom > rc.top) {
    return rc;
  }
  RECT live{};
  if (SUCCEEDED(el->get_CurrentBoundingRectangle(&live))) return live;
  return rc;
}

// 从 node 向下找包含 pt 的**最深**元素（3.35.6）。
//
// 为什么必须向下：VSCode / Chrome 这类 Electron/Chromium 应用是**单 HWND**，从根元素
// 只向上走祖先永远只能拿到整窗 —— 用户反馈「元素档只能选整个 VSCode」就是这么来的。
// Tools3000 的 WindowElementDetector 同款做法：从根向下 FindAll 找包含光标的最深元素，
// 再从它向上收整条链。
//
// 3.35.7 教训：**FindAllBuildCache 必须带 CacheRequest**。Chromium 的 UIA provider
// 对 cache request 为 nullptr 的调用返回空数组（3.35.6 实测「所有档都只能选整窗」的
// 直接原因）；Tools3000 同样先 CreateCacheRequest 再 AddProperty(BoundingRectangle)。
//
// 引用约定：命中时返回的元素带一次 AddRef（调用方负责 Release）；返回 nullptr 时
// **不持有** node 的引用（node 由调用方拥有）。
IUIAutomationElement* find_deepest_uia(IUIAutomation* uia, IUIAutomationElement* node,
                                       IUIAutomationCondition* cond,
                                       IUIAutomationCacheRequest* cache, POINT pt, int depth,
                                       int64_t deadline_ms) {
  if (node == nullptr || depth > kUiaMaxDepth || now_ms() > deadline_ms) return nullptr;
  const RECT rc = uia_bounds(node);
  if (rc.right <= rc.left || rc.bottom <= rc.top) return nullptr;
  if (!rect_contains_tol(rc, pt)) return nullptr;  // 不含光标的子树整棵剪掉

  IUIAutomationElementArray* children = nullptr;
  if (SUCCEEDED(node->FindAllBuildCache(TreeScope_Children, cond, cache, &children)) &&
      children != nullptr) {
    int count = 0;
    if (SUCCEEDED(children->get_Length(&count)) && count > 0) {
      const int n = std::min(std::max(count, 0), kUiaMaxChildren);
      for (int i = 0; i < n; ++i) {
        IUIAutomationElement* child = nullptr;
        if (SUCCEEDED(children->GetElement(i, &child)) && child != nullptr) {
          IUIAutomationElement* deeper =
              find_deepest_uia(uia, child, cond, cache, pt, depth + 1, deadline_ms);
          if (deeper != nullptr) {
            // child 的引用由本层 GetElement() 获得，本层负责释放。递归函数返回的
            // deeper 引用交给最外层调用方，不能在这里释放当前 node，否则根调用方
            // 随后的 root_el->Release() 会形成重复释放。
            child->Release();
            children->Release();
            return deeper;
          }
          child->Release();
        }
      }
    }
    children->Release();
  }
  node->AddRef();  // node 命中且没有更深的包含者：交给调用方
  return node;
}

// UIA 链：从光标下的最深元素一路向上取包围盒（最多 8 层）。
// 只在 Elements 档调用；调用方（Daemon）在自己的线程里，且该线程已 CoInitializeEx(MTA)。
std::vector<Candidate> uia_chain(POINT pt, HWND root, int budget_ms, int64_t started,
                                  IUIAutomation* uia) {
  std::vector<Candidate> out;
  if (uia == nullptr) return out;

  // 向上取祖先必须经 TreeWalker：IUIAutomationElement 自身没有 GetParentElement
  // （它只有 GetCurrentPropertyValue / FindAll 那一套，父链导航被刻意放进了 walker）。
  IUIAutomationTreeWalker* walker = nullptr;
  if (FAILED(uia->get_ControlViewWalker(&walker)) || walker == nullptr) {
    return out;
  }

  // 只枚举「控件类」元素：网页/Electron 的文档、文本节点有几千个，不加过滤的话
  // FindAll 本身就足以把识别拖到半秒。Tools3000 用 get_ControlViewCondition。
  IUIAutomationCondition* cond = nullptr;
  uia->get_ControlViewCondition(&cond);
  if (cond == nullptr) {
    VARIANT ctrl{};
    ctrl.vt = VT_BOOL;
    ctrl.boolVal = VARIANT_TRUE;
    uia->CreatePropertyCondition(UIA_IsControlElementPropertyId, ctrl, &cond);
  }

  // CacheRequest（3.35.7）：Chromium 系 provider 对 cache request 为空的
  // FindAllBuildCache 返回空数组 —— 没有它「元素」档对 VSCode 永远只有整窗。
  IUIAutomationCacheRequest* cache = nullptr;
  if (SUCCEEDED(uia->CreateCacheRequest(&cache)) && cache != nullptr) {
    cache->AddProperty(UIA_BoundingRectanglePropertyId);
    cache->AddProperty(UIA_IsOffscreenPropertyId);
    cache->put_TreeScope(TreeScope_Element);
  }

  IUIAutomationElement* deepest = nullptr;
  int deepest_depth = 0;  // 诊断：向下递归到第几层（排查「只能选整窗」用）
  // **优先从 HWND 进树**（ElementFromHandle），而不是 ElementFromPoint：
  // 后者在覆盖层显示期间命中的是覆盖层自己那个元素（它同样是 UIA 树里的一个 HWND 元素），
  // 于是「元素」档给出的永远是整块虚屏 —— 与「整窗 / 控件」看起来毫无区别。
  // 我们已经用 EnumWindows 找到了真正的目标窗口，从这里进树拿到的才是用户想选的东西。
  if (root != nullptr) {
    IUIAutomationElement* root_el = nullptr;
    if (SUCCEEDED(uia->ElementFromHandle(root, &root_el)) && root_el != nullptr) {
      const RECT root_rc = uia_bounds(root_el);
      const int root_area = (root_rc.right - root_rc.left) * (root_rc.bottom - root_rc.top);
      deepest = find_deepest_uia(uia, root_el, cond, cache, pt, 0, started + std::max(budget_ms, 150));
      root_el->Release();
      // 深度粗记：命中元素的包围盒面积远小于整窗即视为「深入成功」。
      // 3.35.8 修正：原来拿 out.front() 做分母 —— 那时 out 还是空的（向上收链在后面），
      // 面积恒 0、比较恒 false，日志永远 deep=0，把「其实深入成功」误报成「没进来」。
      if (deepest != nullptr && root_area > 0) {
        const RECT drc = uia_bounds(deepest);
        const int area = (drc.right - drc.left) * (drc.bottom - drc.top);
        deepest_depth = (area > 0 && area < root_area / 4) ? 1 : 0;
      }
    }
  }
  if (deepest == nullptr) {
    // 兜底：根路径没找到命中（矩形异常 / 预算耗尽）时退回 ElementFromPoint。
    IUIAutomationElement* el = nullptr;
    if (SUCCEEDED(uia->ElementFromPoint(pt, &el)) && el != nullptr) deepest = el;
  }
  if (deepest != nullptr) {
    IUIAutomationElement* cur = deepest;
    for (int depth = 0; depth < 8 && cur != nullptr; ++depth) {
      // 缓存优先、实时兜底（3.35.8）：祖先链上只有 deepest 是从 cache 里取出来的，
      // 它的父级没有缓存属性 —— uia_bounds 会自己回退 Current，不必在这里分支。
      const RECT rc = uia_bounds(cur);
      if (rc.right > rc.left && rc.bottom > rc.top) {
        BOOL offscreen = FALSE;
        if (FAILED(cur->get_CachedIsOffscreen(&offscreen))) {
          cur->get_CurrentIsOffscreen(&offscreen);
        }
        if (offscreen == FALSE) {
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
  if (cache != nullptr) cache->Release();  // 向上收链也要用它读缓存属性，放在最后
  if (cond != nullptr) cond->Release();
  walker->Release();
  // 诊断（3.35.7）：「元素档只能选整窗」的排查入口 —— deep=0 且候选只有整窗
  // 说明 CacheRequest 缺失 / provider 不支持；deep=1 说明深入成功、问题在别处。
  if (!out.empty() && deepest != nullptr) {
    char line[128];
    std::snprintf(line, sizeof(line), "uia chain n=%d deep=%d first=%dx%d",
                  static_cast<int>(out.size()), deepest_depth,
                  out.front().rc.right - out.front().rc.left,
                  out.front().rc.bottom - out.front().rc.top);
    gui::debug_log::append(L"screenshot.log", line);
  }
  return out;
}

}  // namespace

std::vector<Candidate> chain_at_with_uia(POINT pt, Level level, int budget_ms, HWND exclude,
                                         IUIAutomation* uia) {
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
      for (const Candidate& c : uia_chain(pt, root, remaining, now_ms(), uia)) push_unique(out, c);
    }
  }

  // 从大到小排序：索引 0 永远是整个窗口。面积相同时保持 Win32 结果在前
  // （UIA 的矩形常常与子窗口完全一致，稳定排序让滚轮手感不抖）。
  std::stable_sort(out.begin(), out.end(), [](const Candidate& a, const Candidate& b) {
    return area_of(a.rc) > area_of(b.rc);
  });
  return out;
}

std::vector<Candidate> chain_at(POINT pt, Level level, int budget_ms, HWND exclude) {
  if (level != Level::Elements) {
    return chain_at_with_uia(pt, level, budget_ms, exclude, nullptr);
  }
  // 同步调用（离屏诊断 / 覆盖层的兜底路径）只做一次识别：临时创建并释放。
  IUIAutomation* uia = create_uia();
  std::vector<Candidate> out = chain_at_with_uia(pt, level, budget_ms, exclude, uia);
  if (uia != nullptr) uia->Release();
  return out;
}

// ───────────────────────── Daemon ─────────────────────────

struct Daemon::Impl {
  std::mutex mu;
  std::condition_variable cv;
  bool stopping = false;
  bool pending = false;
  bool running = false;
  POINT pt{};
  Level level = Level::Elements;
  HWND exclude = nullptr;
  HWND notify = nullptr;
  UINT msg = 0;
  std::vector<Candidate> result;
  bool has_result = false;
  // 声明在全部共享状态之后：析构时 jthread 先于它访问的结果槽和句柄状态销毁。
  std::jthread thread;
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
    impl_->stopping = false;
    impl_->pending = false;
    impl_->running = true;
  }
  impl_->thread = std::jthread([this](std::stop_token stop_token) { run(stop_token); });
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
    impl_->stopping = true;
    impl_->thread.request_stop();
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
    if (impl_->stopping) return;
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
  out = std::move(impl_->result);  // 取走即转移，不再为一份 4K 候选链留两份副本
  impl_->has_result = false;
  return true;
}

void Daemon::run(std::stop_token stop_token) {
  // UIA 是 COM 组件，线程必须自己初始化。MTA 是有意的：覆盖层的 UI 线程是 STA，
  // 在 STA 上等跨进程调用会把整条消息队列卡住（正是「鼠标一动就卡」的成因）。
  const HRESULT co = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  IUIAutomation* uia = nullptr;

  for (;;) {
    POINT pt{};
    Level level = Level::Elements;
    HWND exclude = nullptr;
    HWND notify = nullptr;
    UINT msg = 0;
    {
      std::unique_lock<std::mutex> lock(impl_->mu);
      impl_->cv.wait(lock, [this, &stop_token] {
        return stop_token.stop_requested() || impl_->pending;
      });
      if (stop_token.stop_requested()) break;
      impl_->pending = false;
      pt = impl_->pt;
      level = impl_->level;
      exclude = impl_->exclude;
      notify = impl_->notify;
      msg = impl_->msg;
    }

    // UIA 实例整场会话复用：首次需要 Elements 时创建，线程退出时释放。
    if (level == Level::Elements && uia == nullptr && SUCCEEDED(co)) uia = create_uia();
    std::vector<Candidate> chain = chain_at_with_uia(pt, level, 150, exclude, uia);
    if (stop_token.stop_requested()) break;

    {
      std::lock_guard<std::mutex> lock(impl_->mu);
      if (stop_token.stop_requested()) break;
      impl_->result = std::move(chain);
      impl_->has_result = true;
      notify = impl_->notify;
      msg = impl_->msg;
      // 与 stop() 的 request_stop 同锁串行化：停止开始后不会再回投迟到消息。
      if (notify != nullptr && msg != 0) ::PostMessageW(notify, msg, 0, 0);
    }
  }

  if (uia != nullptr) uia->Release();
  if (SUCCEEDED(co)) ::CoUninitialize();
}

}  // namespace screenshot::snap
