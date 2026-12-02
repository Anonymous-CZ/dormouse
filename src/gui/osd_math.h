// 热键数值提示浮层（OSD）的尺寸 / 元素排布 / 落点 / alpha 曲线 / 文案纯函数。
//
// 刻意不 include <windows.h>、也不依赖 widgets.h 的 RectF：与 slider_math.h、
// quick_panel_math.h、power_alert_math.h 同一约定 —— 绘制与决策共用同一份几何
//（画在一处、算在另一处是这类浮层最常见的错位缺陷），且几何与文案能被
// test_osd_math 独立链接回归。
//
// 几何数值与文案规则的真源是 docs/superpowers/specs/2026-10-10-hibernate-ctl-hotkey-osd-design.md，
// 改这里必须同步那份文档。
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>

namespace gui {
namespace osd_math {

// 逻辑尺寸（96-DPI 单位；物理像素由 GDI+ 世界变换统一缩放）。
inline constexpr float kCardW = 264.0f;
inline constexpr float kPad = 16.0f;
inline constexpr float kRowH = 48.0f;      // 值行高（widgets.h 的 font 4 等宽数字住在这里）
inline constexpr float kGapBar = 10.0f;    // 值行 → 进度条
inline constexpr float kBarH = 6.0f;
inline constexpr float kGapSub = 8.0f;     // 进度条 → 副行
inline constexpr float kSubH = 16.0f;
inline constexpr float kRadius = 12.0f;
inline constexpr float kIconSize = 22.0f;
inline constexpr float kIconGap = 12.0f;
// 距工作区右下角的边距。与 power_alert 的「水平居中、上方 1/3」错开，两者可同时出现。
inline constexpr float kMargin = 24.0f;

// 时序：0.8s 保持 + 0.6s 淡出（总 1.4s）。连续触发只重设起点，不重播出现动画。
//
// 淡出为什么是 0.6s 而不是 0.2s：alpha 只在主窗口**200ms 一档**的心跳
//（paint_cadence::kActiveIntervalMs）上跳变，淡出窗口必须在那个采样网格上仍然可见。
// 原先 kFadeMs 恰好等于心跳周期（0.2s），窗口 (1.2s, 1.4s) 在 200ms 网格上一个中间点
// 都落不到 —— alpha_at(kHoldMs) 恰好恒为 255、expired_at(kTotalMs) 恰好为真，于是实机
// 表现是「到点直接消失」，淡出等于不存在。0.6s 的窗口无论采样相位如何都至少采到 2 个
// 中间 alpha（见 test_osd_math 的按生产节拍采样用例）；总时长仍是 1.4s，保持段相应缩到
// 0.8s。不新增定时器，也不提高心跳频率。
inline constexpr int64_t kHoldMs = 800;
inline constexpr int64_t kFadeMs = 600;
inline constexpr int64_t kTotalMs = kHoldMs + kFadeMs;

struct Box {
  float x = 0, y = 0, w = 0, h = 0;
};

struct Card {
  float width = kCardW;
  float height = 0.0f;
  Box icon;   // x 起于内边距，宽 = 图标边长（中心 = x + w / 2）
  Box value;  // 主数值文本
  Box bar;    // 进度条轨道
  Box sub;    // 副行（无副行时整框为 0）
  bool has_sub = false;
};

// 卡片高度按副行有无收放：不留空行程（无副行的音量提示比有副行的矮 24）。
inline float card_height(bool has_subtitle) {
  return kPad + kRowH + kGapBar + kBarH + (has_subtitle ? kGapSub + kSubH : 0.0f) + kPad;
}

// 自上而下逐块排布。
inline Card layout(bool has_subtitle) {
  Card c;
  c.width = kCardW;
  c.height = card_height(has_subtitle);
  c.has_sub = has_subtitle;
  c.icon = Box{kPad, kPad, kIconSize, kRowH};
  const float value_x = kPad + kIconSize + kIconGap;
  c.value = Box{value_x, kPad, kCardW - value_x - kPad, kRowH};
  c.bar = Box{kPad, kPad + kRowH + kGapBar, kCardW - kPad * 2.0f, kBarH};
  if (has_subtitle) {
    c.sub = Box{kPad, c.bar.y + kBarH + kGapSub, kCardW - kPad * 2.0f, kSubH};
  }
  return c;
}

// 进度比例：钳制到 [0,1]（负宽度矩形在 GDI+ 下会画出诡异图形）。
inline float fraction(int percent) {
  return static_cast<float>(std::clamp(percent, 0, 100)) / 100.0f;
}

// 落点：工作区右下角、距两边 kMargin；卡片比工作区还大（极小屏 / 极高 DPI）时退化为
// 工作区左上角 —— 宁可靠边，也不要半个浮层在屏外。
//
// 取整用 std::lround 而不是 (int)(v + 0.5f)：副屏在主屏**左侧**时工作区坐标是负数
//（如 -1920），(int) 的向零截断会把 -288.0 变成 -287，右边距凭空少 1px（左边距同理）。
inline void position(float work_left, float work_top, float work_w, float work_h, float card_w,
                     float card_h, int* out_x, int* out_y) {
  float x = work_left + work_w - kMargin - card_w;
  float y = work_top + work_h - kMargin - card_h;
  // 两个上溢钳制只在小屏退化（卡片比工作区还大）时才有意义：宁可贴左上角，也不要
  // 半张卡片在屏外。
  if (x + card_w > work_left + work_w) x = work_left + work_w - card_w;
  if (y + card_h > work_top + work_h) y = work_top + work_h - card_h;
  if (x < work_left) x = work_left;
  if (y < work_top) y = work_top;
  if (out_x) *out_x = static_cast<int>(std::lround(x));
  if (out_y) *out_y = static_cast<int>(std::lround(y));
}

// alpha：前 kHoldMs 恒 255，随后 kFadeMs 线性降到 0，kTotalMs 之后恒 0。
// 负 elapsed（时钟回拨 / 刚 show 完同一毫秒）一律按「刚开始」处理，绝不输出负 alpha。
inline int alpha_at(int64_t elapsed_ms) {
  if (elapsed_ms <= 0) return 255;
  if (elapsed_ms <= kHoldMs) return 255;
  if (elapsed_ms >= kTotalMs) return 0;
  const float t = static_cast<float>(elapsed_ms - kHoldMs) / static_cast<float>(kFadeMs);
  return static_cast<int>(255.0f * (1.0f - t) + 0.5f);
}

inline bool expired_at(int64_t elapsed_ms) { return elapsed_ms >= kTotalMs; }

// ───────────────────────── 文案 ─────────────────────────

// 主值：光标屏不支持亮度时如实写「不支持」，否则百分比（0% / 100% 照常显示）。
inline std::string value_text(bool unsupported, int percent) {
  if (unsupported) return "不支持";
  return std::to_string(percent) + "%";
}

// 副行优先级：**unsupported > muted > adjusted_monitors**（`osd.h` 的 View 上有同一条说明）。
// 光标屏不支持亮度时「静音中」没有意义（那是音量侧的状态），所以让「不支持」压过它 ——
// 这是有意的优先级，不是笔误。返回空串表示不该有副行（卡片相应变矮）。
inline std::string subtitle_text(bool unsupported, bool muted, int adjusted_monitors) {
  if (unsupported) {
    if (adjusted_monitors <= 0) return std::string();
    return "已调节其他 " + std::to_string(adjusted_monitors) + " 块屏";
  }
  if (muted) return "静音中";
  if (adjusted_monitors >= 2) {
    return "全部 " + std::to_string(adjusted_monitors) + " 块屏已一并调节";
  }
  return std::string();
}

// 有没有副行 —— 绘制与定位必须问同一个函数，否则会出现「按有副行的高度开窗、
// 却画了没有副行的内容」这种底部空一块的错位。
inline bool has_subtitle(bool unsupported, bool muted, int adjusted_monitors) {
  return !subtitle_text(unsupported, muted, adjusted_monitors).empty();
}

}  // namespace osd_math
}  // namespace gui
