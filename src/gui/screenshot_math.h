// 截图选区 / 覆盖层几何的纯逻辑（3.23.0）。
//
// 与 hotkey_math.h / scroll_math.h 同一约定：**刻意不 include <windows.h>**，也不依赖
// GDI+ / GUI 状态。覆盖层绘制、命中测试、窗口过程的鼠标处理三处共用这一份换算 ——
// 撕裂成两份的表现是「手柄画在这里、拖的却是那里」，而这类偏差在截图里几乎是常态
// （选区只有几个像素时，手柄矩形互相覆盖，靠遍历顺序撞一个就必然错）。
//
// 坐标系约定（全文件统一，改之前先读完）：
//   · 所有矩形都是**虚屏物理像素**坐标（左上 + 宽高），不是逻辑单位、不是 DIP。
//     覆盖层窗口铺满整个虚屏，客户区原点即虚屏原点，因此虚屏坐标 = 客户区坐标。
//   · 宽高可以为 0（表示「空」），但**绝不出现负宽高**：反向拖拽在 normalize() 里
//     就转成正矩形。负宽高会让 handle_rects 把 8 个手柄全摆到反方向去。
//   · 右/下边界是**开区间**（right() 本身不在矩形内），与 Win32 的 RECT 约定一致 ——
//     BitBlt / GDI+ 的矩形语义都是「右开下开」，混用闭区间会让选区少最后一行像素。
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>

namespace gui::screenshot_math {

// ───────────────────────── 基础类型 ─────────────────────────

struct PointI {
  int x = 0;
  int y = 0;
};

struct SizeI {
  int w = 0;
  int h = 0;
};

struct RectI {
  int x = 0;
  int y = 0;
  int w = 0;
  int h = 0;

  int right() const { return x + w; }
  int bottom() const { return y + h; }
  bool empty() const { return w <= 0 || h <= 0; }
  int area() const { return empty() ? 0 : w * h; }

  bool contains(int px, int py) const {
    return px >= x && py >= y && px < x + w && py < y + h;
  }
  bool contains(const PointI& p) const { return contains(p.x, p.y); }

  // 中心点（手柄锚定、工具栏居中都用它）。整数除法向下取整：1px 宽的选区中心
  // 落在原点上，与「手柄压在像素上」的视觉一致。
  PointI center() const { return PointI{x + w / 2, y + h / 2}; }
};

inline bool operator==(const RectI& a, const RectI& b) {
  return a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h;
}

// ───────────────────────── 选区规范化 / 夹紧 ─────────────────────────

// 两个拖拽端点 → 正矩形（左上原点 + 非负宽高）。
inline RectI normalize(const PointI& a, const PointI& b) {
  RectI r;
  r.x = std::min(a.x, b.x);
  r.y = std::min(a.y, b.y);
  r.w = std::abs(a.x - b.x);
  r.h = std::abs(a.y - b.y);
  return r;
}

// 求交并夹进 bounds（结果保证非负宽高；完全在外时返回空矩形，坐标保留在边界上）。
inline RectI clamp_to(const RectI& r, const RectI& bounds) {
  const int x1 = std::max(r.x, bounds.x);
  const int y1 = std::max(r.y, bounds.y);
  const int x2 = std::min(r.right(), bounds.right());
  const int y2 = std::min(r.bottom(), bounds.bottom());
  if (x2 <= x1 || y2 <= y1) return RectI{x1, y1, 0, 0};
  return RectI{x1, y1, x2 - x1, y2 - y1};
}

inline bool rect_overlaps(const RectI& a, const RectI& b) {
  return !a.empty() && !b.empty() && a.x < b.right() && b.x < a.right() && a.y < b.bottom() &&
         b.y < a.bottom();
}

// 并集包围盒（脏矩形合并用：不相交也照样给包围盒，调用方自己判 overlaps）。
inline RectI rect_union(const RectI& a, const RectI& b) {
  if (a.empty()) return b;
  if (b.empty()) return a;
  const int x1 = std::min(a.x, b.x);
  const int y1 = std::min(a.y, b.y);
  const int x2 = std::max(a.right(), b.right());
  const int y2 = std::max(a.bottom(), b.bottom());
  return RectI{x1, y1, x2 - x1, y2 - y1};
}

// 四周外扩（描边 / 手柄不被画布边缘裁掉半个像素）。
inline RectI inflate(const RectI& r, int d) {
  return RectI{r.x - d, r.y - d, r.w + 2 * d, r.h + 2 * d};
}

// ───────────────────────── 8 手柄 ─────────────────────────

// 顺序即 handle_rects() 的数组下标（也即绘制顺序）。None 只用于「没命中」。
enum class Handle {
  TopLeft = 0,
  Top = 1,
  TopRight = 2,
  Right = 3,
  BottomRight = 4,
  Bottom = 5,
  BottomLeft = 6,
  Left = 7,
  None = -1,
};

inline constexpr int kHandleCount = 8;

inline bool handle_is_corner(Handle h) {
  return h == Handle::TopLeft || h == Handle::TopRight || h == Handle::BottomRight ||
         h == Handle::BottomLeft;
}

// 手柄的**锚点**（不在矩形内取整，矩形由 handle_rects 按中心对齐算）。
inline PointI handle_anchor(const RectI& sel, Handle h) {
  const int cx = sel.x + sel.w / 2;
  const int cy = sel.y + sel.h / 2;
  switch (h) {
    case Handle::TopLeft:
      return PointI{sel.x, sel.y};
    case Handle::Top:
      return PointI{cx, sel.y};
    case Handle::TopRight:
      return PointI{sel.right(), sel.y};
    case Handle::Right:
      return PointI{sel.right(), cy};
    case Handle::BottomRight:
      return PointI{sel.right(), sel.bottom()};
    case Handle::Bottom:
      return PointI{cx, sel.bottom()};
    case Handle::BottomLeft:
      return PointI{sel.x, sel.bottom()};
    case Handle::Left:
      return PointI{sel.x, cy};
    case Handle::None:
    default:
      return PointI{cx, cy};
  }
}

// 8 个手柄矩形（边长 size，以锚点为中心）。下标 = Handle 的取值。
inline std::array<RectI, kHandleCount> handle_rects(const RectI& sel, int size) {
  std::array<RectI, kHandleCount> out{};
  const int half = size / 2;
  for (int i = 0; i < kHandleCount; ++i) {
    const PointI a = handle_anchor(sel, static_cast<Handle>(i));
    out[static_cast<std::size_t>(i)] = RectI{a.x - half, a.y - half, size, size};
  }
  return out;
}

// 点是否命中某个手柄。选区小于 3 个手柄宽时，对向手柄会重叠 —— 此时按
// **离哪个锚点中心最近**取一个，而不是「谁先注册谁优先」：遍历顺序决定的命中
// 会让用户点在左半边却拖到右半边去，且这种错误随选区尺寸变化而漂移，极难复现。
inline Handle hit_handle(const RectI& sel, const PointI& pt, int size, int min_size) {
  // min_size 只作为「选区是否小到手柄重叠」的提示参数保留在签名里（调用方与
  // resize_by_handle 共用同一份最小尺寸），命中判定本身按最近锚点走，对重叠天然正确。
  (void)min_size;
  const auto rects = handle_rects(sel, size);
  Handle best = Handle::None;
  long long best_dist = 0;
  for (int i = 0; i < kHandleCount; ++i) {
    if (!rects[static_cast<std::size_t>(i)].contains(pt)) continue;
    const PointI a = handle_anchor(sel, static_cast<Handle>(i));
    const long long dx = static_cast<long long>(pt.x - a.x);
    const long long dy = static_cast<long long>(pt.y - a.y);
    const long long dist = dx * dx + dy * dy;
    if (best == Handle::None || dist < best_dist) {
      best = static_cast<Handle>(i);
      best_dist = dist;
    }
  }
  return best;
}

// 拖某个手柄 dx/dy → 新选区。规则（与截图工具的通行手感一致）：
//   · 拖角：两条边同时动；拖边：只动一条边，另一维度完全不变；
//   · 越过对边时**停在最小尺寸**而不是翻转（翻转会让用户以为选区跳到了另一边）；
//   · 结果必须留在 bounds 内 —— 拖出屏幕后选区就再也抓不回来了。
inline RectI resize_by_handle(const RectI& sel, Handle h, int dx, int dy, int min_size,
                              const RectI& bounds) {
  if (min_size < 1) min_size = 1;
  int l = sel.x;
  int t = sel.y;
  int r = sel.right();
  int b = sel.bottom();

  switch (h) {
    case Handle::TopLeft:
      l += dx;
      t += dy;
      break;
    case Handle::Top:
      t += dy;
      break;
    case Handle::TopRight:
      r += dx;
      t += dy;
      break;
    case Handle::Right:
      r += dx;
      break;
    case Handle::BottomRight:
      r += dx;
      b += dy;
      break;
    case Handle::Bottom:
      b += dy;
      break;
    case Handle::BottomLeft:
      l += dx;
      b += dy;
      break;
    case Handle::Left:
      l += dx;
      break;
    case Handle::None:
    default:
      return sel;
  }

  // 最小尺寸：按「哪条边被拖动」决定把哪条边推回去，另一条边保持不动。
  const bool left_moved = (h == Handle::TopLeft || h == Handle::Left || h == Handle::BottomLeft);
  const bool right_moved = (h == Handle::TopRight || h == Handle::Right || h == Handle::BottomRight);
  const bool top_moved = (h == Handle::TopLeft || h == Handle::Top || h == Handle::TopRight);
  const bool bottom_moved =
      (h == Handle::BottomLeft || h == Handle::Bottom || h == Handle::BottomRight);

  if (right_moved && r - l < min_size) r = l + min_size;
  if (left_moved && r - l < min_size) l = r - min_size;
  if (bottom_moved && b - t < min_size) b = t + min_size;
  if (top_moved && b - t < min_size) t = b - min_size;

  // 夹进 bounds：只把越界的那条边推回来（另一条边原地不动），因此「撞边」表现为
  // 选区缩到边界为止，而不是整块平移。
  if (l < bounds.x) l = bounds.x;
  if (t < bounds.y) t = bounds.y;
  if (r > bounds.right()) r = bounds.right();
  if (b > bounds.bottom()) b = bounds.bottom();

  // 夹紧之后可能又小于最小尺寸（例如 bounds 本身比 min_size 还小）。
  if (r - l < min_size) {
    if (right_moved) {
      r = std::min(bounds.right(), l + min_size);
    } else {
      l = std::max(bounds.x, r - min_size);
    }
  }
  if (b - t < min_size) {
    if (bottom_moved) {
      b = std::min(bounds.bottom(), t + min_size);
    } else {
      t = std::max(bounds.y, b - min_size);
    }
  }
  return RectI{l, t, std::max(0, r - l), std::max(0, b - t)};
}

// ───────────────────────── 方向键微移 ─────────────────────────

// 方向键步进：普通 1px（对齐到像素是截图工具的刚需），Shift 10px。
inline int nudge_step(bool shift) { return shift ? 10 : 1; }

// 整块平移并夹进 bounds。**撞边时保持宽高不变**（平移被截断，而不是缩框）：
// 缩框那条路走下去，用户按两下左方向键就会把选区弄没。
inline RectI nudge(const RectI& r, int dx, int dy, const RectI& bounds) {
  RectI out = r;
  const int max_x = std::max(bounds.x, bounds.right() - r.w);
  const int max_y = std::max(bounds.y, bounds.bottom() - r.h);
  out.x = std::clamp(r.x + dx, bounds.x, max_x);
  out.y = std::clamp(r.y + dy, bounds.y, max_y);
  return out;
}

// ───────────────────────── 工具栏锚定 ─────────────────────────

// 工具栏优先放在选区**下方**（与 sniplite 一致：下方是桌面最空的一侧）；
// 下方放不下翻到上方；上下都放不下就塞进选区内部（小选区时唯一不挡内容的选择）。
inline RectI anchor_toolbar(const RectI& sel, const SizeI& bar, const RectI& screen, int gap) {
  int y = sel.bottom() + gap;
  if (y + bar.h > screen.bottom()) {
    const int above = sel.y - gap - bar.h;
    if (above >= screen.y) {
      y = above;
    } else {
      y = sel.y + (sel.h - bar.h) / 2;
    }
  }
  y = std::clamp(y, screen.y, std::max(screen.y, screen.bottom() - bar.h));

  int x = sel.x + (sel.w - bar.w) / 2;
  x = std::clamp(x, screen.x, std::max(screen.x, screen.right() - bar.w));
  return RectI{x, y, bar.w, bar.h};
}

// ───────────────────────── 放大镜取样 ─────────────────────────

// 放大镜显示的是「光标周围 cols × rows 个像素」。取样矩形**保持尺寸、整体平移**进
// bounds（不是收缩矩形）：收缩会让屏幕角落的格子与中间的格子倍率不一致，
// 而那正是用户拿它取色时最需要精确的地方。
inline RectI magnifier_source(const PointI& cursor, int cols, int rows, const RectI& bounds) {
  if (cols < 1) cols = 1;
  if (rows < 1) rows = 1;
  const int max_x = std::max(bounds.x, bounds.right() - cols);
  const int max_y = std::max(bounds.y, bounds.bottom() - rows);
  const int x = std::clamp(cursor.x - cols / 2, bounds.x, max_x);
  const int y = std::clamp(cursor.y - rows / 2, bounds.y, max_y);
  return RectI{x, y, cols, rows};
}

// ───────────────────────── 文案 ─────────────────────────

inline std::string size_label(int w, int h) {
  return std::to_string(w) + " × " + std::to_string(h);
}

inline std::string coord_label(int x, int y) {
  return "(" + std::to_string(x) + ", " + std::to_string(y) + ")";
}

// 选区标签（尺寸 + 坐标）。覆盖层拖框时贴在选框右上角的那一行。
inline std::string selection_label(const RectI& r) {
  return size_label(r.w, r.h) + "  " + coord_label(r.x, r.y);
}

// 0xRRGGBB → "#RRGGBB"（大写，与设计稿/取色器一致）。
inline std::string hex_label(uint32_t rgb) {
  static const char* kHex = "0123456789ABCDEF";
  std::string out = "#";
  for (int shift = 20; shift >= 0; shift -= 4) {
    out.push_back(kHex[(rgb >> shift) & 0xF]);
  }
  return out;
}

// 0xRRGGBB → "r, g, b"（十进制，便于直接搜色值）。
inline std::string rgb_label(uint32_t rgb) {
  const int r = static_cast<int>((rgb >> 16) & 0xFF);
  const int g = static_cast<int>((rgb >> 8) & 0xFF);
  const int b = static_cast<int>(rgb & 0xFF);
  return std::to_string(r) + ", " + std::to_string(g) + ", " + std::to_string(b);
}

// ───────────────────────── 候选链悬停跟随 ─────────────────────────

// 光标应跟随哪个候选（3.35.6）。chain 按面积从大到小排列（索引 0 = 整个窗口），
// 返回「光标所在最深候选」的下标；光标不在任何候选里返回 -1（调用方保留当前
// 选区，不闪回整窗）。
//
// 防的症状：候选链算出来了但 chain_index 永远停在 0（最大窗口），用户只能滚轮
// 一格一格手动切（Tools3000 的 autoDetectWindow 是「指向即选」）。
//
// 为什么不做「锁定」：最大候选（整窗）永远包含光标，任何「光标仍在 current 内就
// 保留 current」的规则在 current=0 时都会把自动跟随永久掐死 —— 指向更深的候选
// 必须无条件跟随。手动微调交给滚轮（on_mousewheel 的守卫：光标离开当前候选时
// 忽略滚轮，两种语义互不打架）。
inline int pick_candidate_index(const std::vector<RectI>& chain, const PointI& cursor,
                                int tolerance) {
  if (chain.empty()) return -1;
  int best = -1;
  int best_area = 0;
  for (std::size_t i = 0; i < chain.size(); ++i) {
    const RectI& r = chain[static_cast<std::size_t>(i)];
    if (cursor.x < r.x - tolerance || cursor.x >= r.right() + tolerance ||
        cursor.y < r.y - tolerance || cursor.y >= r.bottom() + tolerance) {
      continue;  // 不含光标
    }
    const int area = r.area();
    if (best < 0 || area < best_area) {
      best = static_cast<int>(i);
      best_area = area;
    }
  }
  return best;
}

// 光标是否仍在候选矩形内（含容差）。滚轮切换守卫用：光标指向别处时自动跟随已经
// 接管，此时滚轮再切会与「指向即选」打架（用户滚一下、选区却跳到另一个窗口上）。
inline bool cursor_in_candidate(const RectI& r, const PointI& cursor, int tolerance) {
  return cursor.x >= r.x - tolerance && cursor.x <= r.right() + tolerance &&
         cursor.y >= r.y - tolerance && cursor.y <= r.bottom() + tolerance;
}

// ───────────────────────── 虚屏 ─────────────────────────

// 全部显示器矩形的联合包围盒（虚屏）。**必须用显示器的物理像素矩形**：
// GetSystemMetrics(SM_CXVIRTUALSCREEN) 在 PerMonitorV2 进程里给的是逻辑值，
// 混排 DPI 下会拼错位置（这块是 sniplite 的 shot.S 与 Win32 文档都强调过的坑）。
inline RectI virtual_bounds(const RectI* monitors, int count) {
  if (monitors == nullptr || count <= 0) return RectI{0, 0, 0, 0};
  RectI out = monitors[0];
  for (int i = 1; i < count; ++i) out = rect_union(out, monitors[i]);
  return out;
}

}  // namespace gui::screenshot_math
