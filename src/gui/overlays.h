// 覆盖层：Toast 通知、模态对话框、内容区滚动条。
// 三者都绘制在页面之上，注册命中也最晚 → 命中优先级最高（hit_test 反向遍历）。
#pragma once

#include <string>
#include <vector>

#include "gui/frame_context.h"
#include "gui/ui_state.h"

namespace gui {

// ───────────────────────── Toast ─────────────────────────

struct Toast {
  std::string text;
  Tone tone = Tone::Neutral;
  bool sticky = false;  // danger 级不自动过期
  int64_t shown_at_ms = 0;
};

// 线程安全的 Toast 队列（云端线程 push、UI 线程绘制）。
// 绘制前先拷贝快照再在锁外绘制 —— 原先持锁绘制会让云端线程的 push 阻塞 UI 帧。
class ToastQueue {
 public:
  void push(std::string text, Tone tone);

  // 清理过期项并返回快照。调用方必须在锁外绘制返回结果。
  std::vector<Toast> snapshot_for_draw(int64_t now);

  // 供**重绘降频判定**：当前是否存在「还需要再画一帧」的 Toast（线程安全）。
  //
  // 语义刻意不是「有没有可见的 Toast」—— Toast 的画面是静态的（无入场/退场动画），
  // 一旦画上屏幕就只是一张静止的图，再按 5Hz 整窗重绘纯属浪费。真正需要补帧的只有两种时刻：
  //   1) 刚入队（≤kToastSettleMs）：云端线程 push 之后自己没法 invalidate，
  //      只能靠心跳那一拍把它画出来，因此这段时间必须保持重绘；
  //   2) 即将过期（剩余 ≤kToastSettleMs）：补一帧把它擦掉（真正移除发生在绘制时的
  //      snapshot_for_draw，因此过期后还会再补一帧，随后自然停下）。
  // **sticky（danger）Toast 没有过期时刻**：入场补帧之后它就是静止画面，不该再占节拍。
  // 3.12.3 之前这里用的是「有可见 Toast 就返回 true」，于是一条常驻错误提示（例如注册失败）
  // 会把 UI 永久钉在 5Hz 整窗重绘上 —— 实测约 20% 单核，且与声音锁是否开启无关。
  bool needs_repaint(int64_t now) const;
  // 已静止的 Toast 也能盖住时钟，不能直接向它下面的缓存写字。
  bool empty() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return items_.empty();
  }

 private:
  mutable std::mutex mutex_;  // has_visible() 为 const，需 mutable 以在常量方法内加锁
  std::vector<Toast> items_;
};

// 全局唯一队列（进程内所有 Toast 共享；push 线程安全）。
ToastQueue& toast_queue();

// 供 window.cpp 的公共 API（字符串 tone）转换用。
Tone toast_tone_from_string(const std::string& tone);

// 绘制 Toast（右下角堆叠，最多 3 条）。
void draw_toasts(FrameContext& fc);

// ───────────────────────── 模态对话框 ─────────────────────────

// 遮罩 + Grace / 撤销唤醒 / 撤销休眠 / 升级 / 软件选择 / 时刻选择对话框。
// Grace 倒计时到期由 window.cpp 的 WM_TIMER 处理，这里只负责绘制。
void draw_dialog(FrameContext& fc);

// ───────────────────────── 滚动条 ─────────────────────────

// 内容可视区滚动条（目前仅设置页内容会超高）。
// viewport 必须是「未滚动」的布局；此前实现误用了滚动后的坐标，
// 导致滚动条本身随内容一起上移漂移，这里修正为固定贴住可视区。
void draw_scrollbar(FrameContext& fc, const Layout& viewport, float scroll_offset,
                    float max_offset);

// ───────────────────────── 悬浮提示 ─────────────────────────

// 悬浮功能提示气泡（按钮作用说明）。
//
// 状态（文案 / 锚点 / 是否已到弹出时机）全部由 window.cpp 在鼠标事件与 WM_TIMER 里维护，
// 本函数只负责画，且必须放在整个绘制序列的最后一步、且在内容区 SetClip/Restore 之外 ——
// 软件控制页行内按钮紧贴卡片右缘，被内容裁剪会让气泡看起来「被切掉半截」。
// 模态对话框打开时不绘制（对话框是当前唯一焦点，气泡浮在遮罩上会误导用户以为底层还能点）。
void draw_tooltip(FrameContext& fc);

// 本帧气泡的矩形（客户区逻辑坐标）；不显示时 nullopt（未到弹出时机 / 无文案 / 模态打开）。
//
// 3.14.2 起它是**绘制与「原生控件避让」的唯一几何真源**：window.cpp 在画页面**之前**先用它
// 更新 edit_fields 的避让矩形（见 edit_fields::set_avoid_rect 里为什么必须提前），
// draw_tooltip 再用同一个矩形画气泡 —— 两处各算一次迟早会差几像素，
// 那正好是「避让了却还是被压住一条边」的成因。
std::optional<RectF> tooltip_bubble_rect(const UiState& st, float client_w, float client_h);

}  // namespace gui
