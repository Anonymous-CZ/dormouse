// 置顶倒计时浮层的尺寸 / 元素排布 / 文案纯函数。
//
// 刻意不 include <windows.h>、也不依赖 widgets.h 的 RectF：与 slider_math.h、quick_panel_math.h
// 同一约定 —— 绘制与命中用同一份几何（画在一处、命中在另一处是这类浮层最常见的错位缺陷），
// 且几何与文案能被 test_power_alert_math 独立链接回归。
//
// 为什么两种状态共用一个排版：立即动作倒计时与「计划即将自动执行」提醒长得一样，只是文案与
// 按钮不同；分成两套排版后，改一处按钮宽度就会让另一种状态错位。
#pragma once

#include <algorithm>
#include <string>

namespace gui {
namespace power_alert_math {

// 逻辑尺寸（96-DPI 单位；物理像素由 GDI+ 世界变换统一缩放）。
// 236 高 = 24 上边距 + 标题 24 + 副标题 16 + 倒计时行 48 + 进度条 4 + 说明 16 + 按钮 34 + 24 下边距 + 间隙。
inline constexpr float kCardW = 420.0f;
inline constexpr float kCardH = 236.0f;
inline constexpr float kPad = 24.0f;
inline constexpr float kRadius = 12.0f;
inline constexpr float kBtnW = 120.0f;
inline constexpr float kBtnBtnW = 110.0f;  // 次按钮（「知道了」比「取消计划」略窄）
inline constexpr float kBtnH = 34.0f;
inline constexpr float kBtnGap = 12.0f;
inline constexpr float kProgressH = 4.0f;

struct Box {
  float x = 0, y = 0, w = 0, h = 0;
};

struct Card {
  float width = kCardW;
  float height = kCardH;
  Box title;
  Box badge;      // 「来自远程指令」徽章（文案为空时调用方不画）
  Box subtitle;   // 计划名（仅提醒态有文案）
  Box seconds;    // 大号倒计时数字
  Box caption;    // 数字右侧的「秒后进入休眠 / 秒后自动休眠」
  Box progress;   // 进度条
  Box hint;       // 底部说明
  Box primary;    // 主按钮：取消 / 取消计划
  Box secondary;  // 次按钮：知道了（仅提醒态；未使用时整框为 0）
  bool has_secondary = false;
};

// 自上而下逐块排布。remind=false 立即动作倒计时；remind=true 计划执行前提醒。
inline Card layout(bool remind) {
  Card c;
  const float content_x = kPad;
  const float content_w = kCardW - kPad * 2.0f;

  c.title = Box{content_x, kPad, content_w, 24.0f};
  // 徽章贴在标题行右端；是否绘制由 badge() 文案是否为空决定。
  constexpr float kBadgeW = 104.0f;
  c.badge = Box{content_x + content_w - kBadgeW, kPad + 2.0f, kBadgeW, 20.0f};

  c.subtitle = Box{content_x, kPad + 28.0f, content_w, 16.0f};

  const float number_w = 150.0f;
  const float mid_y = kPad + 60.0f;  // = 84
  c.seconds = Box{content_x, mid_y, number_w, 48.0f};
  c.caption = Box{content_x + number_w + kBtnGap, mid_y, content_w - number_w - kBtnGap, 48.0f};

  c.progress = Box{content_x, mid_y + 58.0f, content_w, kProgressH};
  c.hint = Box{content_x, mid_y + 74.0f, content_w, 16.0f};

  const float btn_y = kCardH - kPad - kBtnH;  // = 178
  if (remind) {
    c.has_secondary = true;
    c.secondary = Box{content_x + content_w - kBtnBtnW, btn_y, kBtnBtnW, kBtnH};
    c.primary =
        Box{c.secondary.x - kBtnGap - kBtnW, btn_y, kBtnW, kBtnH};
  } else {
    c.primary = Box{content_x + content_w - kBtnW, btn_y, kBtnW, kBtnH};
  }
  return c;
}

// ───────────────────────── 文案 ─────────────────────────

// 动作名（"hibernate" | "sleep"）→ 中文词。与 power_countdown::action_label 同规则，
// 但这里返回 std::string 以便直接拼句（拼接用 const char* 会退化成指针运算）。
inline std::string action_word(const std::string& action) {
  return action == "sleep" ? "睡眠" : "休眠";
}

// 标题：立即态「即将休眠 / 即将睡眠」；提醒态「计划即将自动执行」。
inline std::string title(bool remind, const std::string& action) {
  return remind ? std::string("计划即将自动执行") : ("即将" + action_word(action));
}

// 大号数字右侧的说明（数字本身由调用方画）。
inline std::string caption(bool remind, const std::string& action) {
  return remind ? ("秒后自动" + action_word(action)) : ("秒后进入" + action_word(action));
}

// 计划名（仅提醒态展示；立即动作没有「哪条计划」的概念）。
inline std::string subtitle(bool remind, const std::string& label) {
  return remind ? label : std::string();
}

// 来源徽章：只有「立即动作 + 远程指令」才标注 —— 本机点击却显示「来自远程指令」是明显的谎话。
inline std::string badge(bool remind, bool from_remote) {
  return (!remind && from_remote) ? std::string("来自远程指令") : std::string();
}

inline std::string hint(bool remind) {
  return remind ? std::string("点「取消计划」可阻止本次执行")
                : std::string("点「取消」可撤销，未保存的工作将会丢失");
}

inline const char* primary_label(bool remind) { return remind ? "取消计划" : "取消"; }
inline const char* secondary_label(bool remind) { return remind ? "知道了" : ""; }

// 进度条比例：剩余/总量，钳制到 [0,1]（负宽度矩形在 GDI+ 下会画出诡异图形）。
inline float progress(float remaining_ms, float total_ms) {
  if (total_ms <= 0.0f) return 0.0f;
  return std::min(1.0f, std::max(0.0f, remaining_ms / total_ms));
}

// 落点：水平居中、竖直位于工作区上方 1/3；超出边界时钳回工作区。
// 卡片比工作区还大（极小屏 / 极高 DPI）时退化为工作区左上角 —— 宁可靠边，也不要半个浮层在屏外。
inline void position(float work_left, float work_top, float work_w, float work_h, float card_w,
                     float card_h, int* out_x, int* out_y) {
  float x = work_left + (work_w - card_w) * 0.5f;
  float y = work_top + (work_h - card_h) / 3.0f;
  if (x + card_w > work_left + work_w) x = work_left + work_w - card_w;
  if (y + card_h > work_top + work_h) y = work_top + work_h - card_h;
  if (x < work_left) x = work_left;
  if (y < work_top) y = work_top;
  if (out_x) *out_x = static_cast<int>(x + 0.5f);
  if (out_y) *out_y = static_cast<int>(y + 0.5f);
}

}  // namespace power_alert_math
}  // namespace gui
