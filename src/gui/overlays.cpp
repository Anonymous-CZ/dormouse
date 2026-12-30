// 覆盖层实现：Toast / 模态对话框 / 滚动条 / 悬浮提示。
#include "gui/overlays.h"

#include "gui/pages.h"

#include <algorithm>
#include <cstdio>
#include <optional>
#include <utility>

#include "clock_hm.h"
#include "gui/home_status.h"
#include "gui/power_countdown.h"
#include "gui/tooltip_math.h"
#include "gui/ui_ids.h"
#include "updater.h"
#include "version.h"

namespace gui {

// ───────────────────────── Toast ─────────────────────────

namespace {

constexpr int64_t kToastLifetimeMs = 4000;
constexpr std::size_t kToastMaxCount = 3;
// 「还需要再画一帧」的时间窗（见 ToastQueue::needs_repaint 的说明）：
// 入队后这段时间内保持重绘（把它画出来），过期前这段时间内保持重绘（把旧画面擦掉）。
constexpr int64_t kToastSettleMs = 500;

}  // namespace

ToastQueue& toast_queue() {
  static ToastQueue queue;
  return queue;
}

Tone toast_tone_from_string(const std::string& tone) {
  if (tone == "success") return Tone::Success;
  if (tone == "caution") return Tone::Caution;
  if (tone == "danger") return Tone::Danger;
  if (tone == "accent") return Tone::Accent;
  return Tone::Neutral;
}

void ToastQueue::push(std::string text, Tone tone) {
  Toast t;
  t.text = std::move(text);
  t.tone = tone;
  t.sticky = (tone == Tone::Danger);
  t.shown_at_ms = now_ms();
  std::lock_guard<std::mutex> lock(mutex_);
  items_.push_back(std::move(t));
  if (items_.size() > kToastMaxCount) items_.erase(items_.begin());
}

std::vector<Toast> ToastQueue::snapshot_for_draw(int64_t now) {
  std::lock_guard<std::mutex> lock(mutex_);
  items_.erase(std::remove_if(items_.begin(), items_.end(),
                              [&](const Toast& t) {
                                return !t.sticky && now - t.shown_at_ms > kToastLifetimeMs;
                              }),
               items_.end());
  return items_;
}

bool ToastQueue::needs_repaint(int64_t now) const {
  std::lock_guard<std::mutex> lock(mutex_);
  for (const auto& t : items_) {
    const int64_t age = now - t.shown_at_ms;
    if (age <= kToastSettleMs) return true;  // 刚入队：补一帧把它画出来
    if (t.sticky) continue;                  // sticky 没有过期时刻，之后就是静止画面
    // 过期前补帧（含已过期但还没被绘制路径清理的那一拍：那一帧正好把它擦掉）。
    if (age > kToastLifetimeMs - kToastSettleMs) return true;
  }
  return false;
}

void draw_toasts(FrameContext& fc) {
  const Palette& p = fc.palette();
  void* gfx = fc.gfx();
  const float W = fc.client_w();
  const float H = fc.client_h();

  // 拷贝快照后在锁外绘制，避免阻塞云端线程的 push
  const std::vector<Toast> visible = toast_queue().snapshot_for_draw(now_ms());

  float y = H - 60;
  for (auto it = visible.rbegin(); it != visible.rend(); ++it) {
    const float tw = measure_text(it->text, 0) + 48;
    const RectF r(W - tw - 16, y, tw, 38);
    draw_card(gfx, r, 8);
    fill_rounded_safe(gfx, RectF(r.x, r.y + 8, 3, r.h - 16), p.tone_fg(it->tone), 1.5f);
    draw_text(gfx, it->text, r.x + 20, r.y, 0, p.text_primary, true, r.h);
    y -= 46;
  }
}

// ───────────────────────── 悬浮提示 ─────────────────────────

namespace {

constexpr float kTooltipPadX = 10.0f;  // 气泡左右内边距（宽度与文字起点共用）
constexpr float kTooltipH = 28.0f;

// 气泡矩形 + 截断后的文案。**同一份几何**既给绘制，也给 window.cpp 的原生控件避让
// （见 overlays.h 的说明），因此它必须是本帧唯一一次测量与落位。
struct TooltipBubble {
  RectF rect;
  std::string text;
};

std::optional<TooltipBubble> tooltip_bubble(const UiState& st, float client_w, float client_h) {
  // 三处不显示：被指控件已移开（文案为空）/ 还没停够 kTooltipDelayMs / 模态对话框打开。
  // 调用方拿到 nullopt 时必须**解除**原生控件避让，否则上一帧收起来的输入框会永久留在隐藏态。
  if (!st.hover_tooltip_shown || st.hover_tooltip.empty() || st.dialog.is_open()) {
    return std::nullopt;
  }

  // 超长文案先按客户区宽度截断：否则 tooltip_math 的钳制会把气泡推到左侧、
  // 甚至反过来盖住被指的按钮（钳制只是保证不出界，不保证不遮锚点）。
  const float max_text_w = client_w - tooltip_math::kPad * 2.0f - kTooltipPadX * 2.0f;
  TooltipBubble bubble;
  bubble.text = ellipsize(st.hover_tooltip, 5, max_text_w);
  const float tip_w = measure_text(bubble.text, 5) + kTooltipPadX * 2.0f;

  const RectF anchor = st.hover_tooltip_anchor;
  const auto at = tooltip_math::place(anchor.x, anchor.y, anchor.w, anchor.h, tip_w, kTooltipH,
                                      client_w, client_h);
  bubble.rect = RectF(at.x, at.y, tip_w, kTooltipH);
  return bubble;
}

}  // namespace

std::optional<RectF> tooltip_bubble_rect(const UiState& st, float client_w, float client_h) {
  const auto bubble = tooltip_bubble(st, client_w, client_h);
  if (!bubble.has_value()) return std::nullopt;
  return bubble->rect;
}

void draw_tooltip(FrameContext& fc) {
  const UiState& st = fc.state();
  const auto bubble = tooltip_bubble(st, fc.client_w(), fc.client_h());
  if (!bubble.has_value()) return;  // 未到弹出时机 / 无文案 / 模态打开

  const Palette& p = fc.palette();
  void* gfx = fc.gfx();
  const RectF r = bubble->rect;

  // control_alt 底 + stroke_strong 描边：深浅两套主题下都与 surface_card 卡片有对比，
  // 但比 Toast 安静 —— 提示是辅助信息，不该盖过主流程。
  fill_rounded_safe(gfx, r, p.control_alt, 6.0f);
  draw_rounded_stroke(gfx, r, p.stroke_strong, 6.0f);
  draw_text(gfx, bubble->text, r.x + kTooltipPadX, r.y, 5, p.text_primary, true, r.h);
}

// ───────────────────────── 模态对话框 ─────────────────────────

namespace {

// ── 「选择时刻」面板（3.15.0）的几何 ──
// 面板 = 标题（带当前值预告）+ 时网格（24 格 / 8 列 3 行）+ 分网格（12 格 / 6 列 2 行）
//        + 「−1 分 / +1 分」精调 + 一行说明 + 按钮行。
// 所有偏移集中在这里，**绘制与高度累加共用同一份** —— 分两处写，改一次格高就会把按钮行
// 挤出卡片（弹层是固定尺寸画法，超出部分直接看不见，不会报错）。
constexpr float kTpCellW = 40.0f;
constexpr float kTpCellH = 26.0f;
constexpr float kTpGapX = 6.0f;
constexpr float kTpGapY = 6.0f;
constexpr float kTpPadX = 28.0f;         // 卡片左右内边距（与其它弹层一致）
constexpr float kTpTitleY = 22.0f;       // 标题行
constexpr float kTpHourLabelY = 58.0f;   // 「时」小标题
constexpr float kTpHourGridY = 78.0f;    // 时网格首行
constexpr float kTpMinuteLabelDy = 18.0f;  // 分小标题相对时网格底部
constexpr float kTpMinuteGridDy = 20.0f;   // 分网格相对它的小标题
constexpr float kTpNoteDy = 18.0f;         // 说明行相对分网格底部
constexpr float kTpNoteH = 16.0f;
constexpr float kTpButtonsH = 34.0f;
constexpr float kTpBottomPad = 46.0f;      // 按钮行距卡片底边

constexpr float tp_grid_height(int rows) {
  if (rows <= 0) return 0.0f;
  return static_cast<float>(rows) * kTpCellH + static_cast<float>(rows - 1) * kTpGapY;
}

constexpr int tp_hour_rows() {
  return time_picker_math::rows_needed(time_picker_math::kHourCells,
                                       time_picker_math::kHourColumns);
}

constexpr int tp_minute_rows() {
  return time_picker_math::rows_needed(time_picker_math::kMinuteCells,
                                       time_picker_math::kMinuteColumns);
}

// 分网格与小标题的 y（时网格底部推出来）。
constexpr float tp_minute_label_y() {
  return kTpHourGridY + tp_grid_height(tp_hour_rows()) + kTpMinuteLabelDy;
}

constexpr float tp_minute_grid_y() { return tp_minute_label_y() + kTpMinuteGridDy; }

constexpr float time_picker_panel_height() {
  return tp_minute_grid_y() + tp_grid_height(tp_minute_rows()) + kTpNoteDy + kTpNoteH +
         kTpBottomPad;
}

// 字节数 → "1.2 MB"（发布物为 MB 级，KB 以下显示精确字节）。
std::string format_size(uint64_t bytes) {
  if (bytes == 0) return {};
  char buf[32];
  if (bytes >= 1024ULL * 1024) {
    std::snprintf(buf, sizeof(buf), "%.1f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
  } else if (bytes >= 1024) {
    std::snprintf(buf, sizeof(buf), "%.0f KB", static_cast<double>(bytes) / 1024.0);
  } else {
    std::snprintf(buf, sizeof(buf), "%llu B", static_cast<unsigned long long>(bytes));
  }
  return buf;
}

}  // namespace

void draw_dialog(FrameContext& fc) {
  const UiState& st = fc.state();
  if (!st.dialog.is_open()) return;
  const Palette& p = fc.palette();
  void* gfx = fc.gfx();

  const float W = fc.client_w();
  const float H = fc.client_h();

  // 遮罩
  fill_rect(gfx, RectF(0, 0, W, H), Color(0, 0, 0, 150));

  // 「目标软件」选择弹层最多显示 8 行，高度随**实际行数**收缩（固定高度会在只有一个软件时
  // 留出一大块空白，看起来像没加载完）。计数用 max(1, …)：没有软件时那行说明文字也要位置。
  const std::vector<std::pair<std::string, std::string>>& pick_items = st.plan_center.picker_items;
  const int pick_rows = std::max(1, std::min<int>(8, static_cast<int>(pick_items.size())));
  const bool pick_more = static_cast<int>(pick_items.size()) > pick_rows;
  const float dw = st.dialog.kind == DlgKind::Update ? 460.0f
                   : st.dialog.kind == DlgKind::PickTime ? 452.0f
                                                         : 440.0f;
  const float dh = st.dialog.kind == DlgKind::Grace   ? 240.0f
                   : st.dialog.kind == DlgKind::Update ? 320.0f
                   : st.dialog.kind == DlgKind::PickProgram
                       ? 146.0f + pick_rows * 36.0f + (pick_more ? 22.0f : 0.0f)
                   // 「选择时刻」：标题 + 时 3 行 + 分 2 行 + 说明 + 按钮行，高度由这几块累加
                   // （见下面的常量；写死数字会在改格高/行距时把按钮挤出去）。
                   : st.dialog.kind == DlgKind::PickTime ? time_picker_panel_height()
                                                         : 190.0f;
  const float dx = (W - dw) / 2;
  const float dy = (H - dh) / 2;
  const RectF frame(dx, dy, dw, dh);
  draw_card(gfx, frame, 8);

  const auto button = [&](const std::string& text, BtnStyle style, const RectF& r, Cmd id) {
    Button b;
    b.text = text;
    b.style = style;
    b.rect = r;
    draw_command_button(fc, b, id);
  };

  if (st.dialog.kind == DlgKind::PickProgram) {
    // 「目标软件」选择器：点一行即选中并关闭（不是确认框，因此只有一个「取消」）。
    // 候选来自 UiState 里打开弹层那一刻拍下的快照 —— 行号与点击命中必须严格同源，
    // 因此这里只用 pick_items（= 同一份快照），不要在现场重新枚举进程/配置。
    draw_text(gfx, "选择目标软件", dx + 28, dy + 22, 2, p.text_primary);
    draw_text(gfx, "只能选已启用且已托管的软件（在「软件」页新增）", dx + 28, dy + 50, 1,
              p.text_tertiary);

    if (pick_items.empty()) {
      draw_text(gfx, "还没有可选的软件配置。", dx + 28, dy + 92, 1, p.text_secondary);
    }
    const int rows_shown = static_cast<int>(pick_items.size()) < pick_rows
                               ? static_cast<int>(pick_items.size())
                               : pick_rows;
    float ry = dy + 78;
    for (int i = 0; i < rows_shown; ++i) {
      const std::string& name = pick_items[static_cast<size_t>(i)].second;
      const bool selected = pick_items[static_cast<size_t>(i)].first == st.plan_center.program_id;
      const RectF row_rect(dx + 24, ry, dw - 48, 32);
      const Cmd cmd = plan_program_cmd(i);
      // 命中必须注册（弹层里的行是它唯一的交互）：`is_dialog_command` 已放行这一段，
      // 少了任何一半都会变成「点软件名没反应」。
      fc.register_hit(row_rect, cmd, name);
      if (selected) {
        fill_rounded_safe(gfx, row_rect, p.accent_subtle, 4);
      } else if (fc.hover_id() == cmd) {
        fill_rounded_safe(gfx, row_rect, p.control_hover, 4);
      }
      draw_text(gfx, ellipsize(name, 0, row_rect.w - 20), row_rect.x + 10, row_rect.y, 0,
                selected ? p.accent : p.text_primary, true, row_rect.h);
      // 选中态另给一个「已选」标记：只靠主色文字在深色主题下不够显眼（与列表行的徽章同一考虑）。
      if (selected) {
        draw_text(gfx, "已选", row_rect.x + row_rect.w - 40, row_rect.y, 5, p.accent, true,
                  row_rect.h);
      }
      ry += 36;
    }
    if (pick_more) {
      draw_text(gfx, "另有 " + std::to_string(pick_items.size() - static_cast<size_t>(pick_rows)) +
                         " 个软件未显示",
                dx + 28, dy + 88.0f + pick_rows * 36.0f, 5, p.text_tertiary);
    }
    button("取消", BtnStyle::Standard, RectF(dx + dw - 100, dy + dh - 46, 84, 32),
           CMD_DLG_CANCEL);
  } else if (st.dialog.kind == DlgKind::PickTime) {
    // 「选择时刻」面板（3.15.0，取代原生 DTP）：时 24 格 + 分 12 格（5 分钟一档）+ 精调。
    // 打开期间原生输入框会被模态避让机制收起来（见 edit_fields 的 avoid/dialog 处理），
    // 所以**当前值必须在标题行里显示出来** —— 否则用户看不到自己正在改的那条时间。
    const std::string current =
        clock_hm::format_hhmm(st.time_picker.hour * 60 + st.time_picker.minute);
    draw_text(gfx, "选择时刻", dx + kTpPadX, dy + kTpTitleY, 2, p.text_primary);
    {
      const float tw = measure_text(current, 3);
      draw_text(gfx, current, dx + dw - kTpPadX - tw, dy + kTpTitleY - 4, 3, p.accent);
    }

    // 格子统一走 draw_toggle_cell（pages.h）：选中 / 悬停 / 常态三态 + 文字按格宽居中，
    // 与唤醒页、计划中心的周几勾选共用同一份实现 —— 免得三处各写一遍再漂移。
    const auto cell = [&](const RectF& r, Cmd cmd, const std::string& text, bool selected) {
      draw_toggle_cell(fc, r, cmd, text, selected, text);
    };

    // 网格几何一律走 time_picker_math::cell_rect —— 命中与绘制同源（它由单测钉死），
    // 页面侧不再自己写一遍「列宽 + 间距」的乘法。
    const auto grid_cell = [&](int index, int columns, float origin_y, float cell_w) {
      const time_picker_math::Rect r = time_picker_math::cell_rect(
          index, columns, dx + kTpPadX, origin_y, cell_w, kTpCellH, kTpGapX, kTpGapY);
      return RectF(r.x, r.y, r.w, r.h);
    };

    draw_text(gfx, "时", dx + kTpPadX, dy + kTpHourLabelY, 1, p.text_secondary);
    for (int i = 0; i < time_picker_math::kHourCells; ++i) {
      char label[4];
      std::snprintf(label, sizeof(label), "%02d", i);
      cell(grid_cell(i, time_picker_math::kHourColumns, dy + kTpHourGridY, kTpCellW),
           time_picker_cmd(i), label, i == st.time_picker.hour);
    }

    draw_text(gfx, "分", dx + kTpPadX, dy + tp_minute_label_y(), 1, p.text_secondary);
    const float minute_grid_y = dy + tp_minute_grid_y();
    for (int i = 0; i < time_picker_math::kMinuteCells; ++i) {
      const int minute = time_picker_math::minute_of_cell(time_picker_math::kHourCells + i);
      char label[4];
      std::snprintf(label, sizeof(label), "%02d", minute);
      cell(grid_cell(i, time_picker_math::kMinuteColumns, minute_grid_y, kTpCellW),
           time_picker_cmd(time_picker_math::kHourCells + i), label,
           minute == st.time_picker.minute);
    }
    {
      // 「±1 分」精调：5 分钟档之外的分钟靠它或直接在输入框里敲（面板只在分网格右侧占
      // 两个格位宽，不动布局高度）。
      const float grid_w = static_cast<float>(time_picker_math::kMinuteColumns) * kTpCellW +
                           static_cast<float>(time_picker_math::kMinuteColumns - 1) * kTpGapX;
      const float bx = dx + kTpPadX + grid_w + 16.0f;
      cell(RectF(bx, minute_grid_y, kTpCellW + 6, kTpCellH),
           time_picker_cmd(time_picker_math::kMinuteDown), "-1", false);
      cell(RectF(bx + kTpCellW + 6 + kTpGapX, minute_grid_y, kTpCellW + 6, kTpCellH),
           time_picker_cmd(time_picker_math::kMinuteUp), "+1", false);
    }

    draw_text(gfx,
              ellipsize("分钟为 5 分钟一档；±1 可精调，也可在输入框里直接敲 HH:MM",
                        5, dw - kTpPadX * 2.0f),
              dx + kTpPadX,
              dy + tp_minute_grid_y() + tp_grid_height(tp_minute_rows()) + kTpNoteDy, 5,
              p.text_tertiary);

    button("取消", BtnStyle::Standard, RectF(dx + dw - kTpPadX - 84, dy + dh - kTpBottomPad, 84,
                                             kTpButtonsH),
           CMD_DLG_CANCEL);
    button("确定", BtnStyle::Accent,
           RectF(dx + dw - kTpPadX - 84 - 12 - 84, dy + dh - kTpBottomPad, 84, kTpButtonsH),
           CMD_DLG_CONFIRM);
  } else if (st.dialog.kind == DlgKind::Grace) {
    // 休眠 / 睡眠唯一的缓冲窗口：没有再上一层的「二次确认」，所以这里必须说清
    // 「还剩几秒」「怎么撤销」「代价是什么」三件事。
    const char* name = power_countdown::action_label(st.dialog.action);
    // 剩余秒数取纯逻辑里的那一份：向上取整，刚点开显示 10 而不是 9（与息屏倒计时同规则）。
    const int remain =
        power_countdown::remaining_seconds(true, now_ms(), st.dialog.grace_deadline_ms);
    draw_text(gfx, std::string("即将") + name, dx + 28, dy + 24, 2, p.text_primary);
    // 倒计数字
    fill_rounded_safe(gfx, RectF(dx + dw / 2 - 26, dy + 56, 52, 52), p.danger_soft, 26);
    draw_text(gfx, std::to_string(remain), dx + dw / 2 - 10, dy + 66, 3, p.danger);
    char sub[96];
    std::snprintf(sub, sizeof(sub), "%d 秒后自动%s · 点「取消」或按 Esc 可撤销", remain, name);
    draw_text(gfx, sub, dx + 28, dy + 120, 1, p.text_secondary);
    draw_text(gfx, "未保存的工作将会丢失。", dx + 28, dy + 144, 1, p.text_tertiary);
    button(std::string("立即") + name, BtnStyle::Danger,
           RectF(dx + dw - 210, dy + dh - 52, 102, 34), CMD_DLG_EXECUTE);
    button("取消", BtnStyle::Standard, RectF(dx + dw - 100, dy + dh - 52, 84, 34),
           CMD_DLG_CANCEL);
  } else if (st.dialog.kind == DlgKind::Disarm) {
    // 多定时器并存后这个按钮是「撤销全部」：条数与「其中几条带重复日程」都必须写在对话框里，
    // 否则用户按旧版「只有一条」的心智点下去，实际撤掉的是好几条。
    const int armed = fc.armed_wake_count();
    int repeating = 0;
    for (const auto& s : fc.schedules()) {
      if (s.action != "wake" || s.status != "armed") continue;
      if (!s.repeat.empty() && s.repeat != "once") ++repeating;
    }
    fill_rounded_safe(gfx, RectF(dx + 28, dy + 26, 44, 44), p.caution_soft, 22);
    draw_icon(gfx, icons::CLOCK, dx + 50, dy + 48, 22, p.caution);
    draw_text(gfx, armed > 1 ? "撤销全部唤醒定时器？" : "撤销唤醒定时器？", dx + 84, dy + 30, 2,
              p.text_primary);
    draw_text(gfx,
              armed > 1 ? (std::to_string(armed) +
                           " 条固件 RTC 定时器将被回收，这些时刻不会自动开机。")
                        : "固件 RTC 定时器将被回收，电脑不会在预定时间自动开机。",
              dx + 84, dy + 56, 1, p.text_secondary);
    // 重复日程会被一并取消（否则「撤销」之后 tick 还会把下一次布防回来）。这一条必须在
    // 对话框里说清楚：用户点「撤销」时看到的是「本次不醒」，实际后果是「以后都不醒」。
    if (repeating > 0) {
      draw_text(gfx,
                repeating > 1 ? (std::to_string(repeating) +
                                 " 条重复日程（每天 / 工作日）会一并取消，之后不再自动布防。")
                              : "重复日程（每天 / 工作日）会一并取消，之后不再自动布防。",
                dx + 84, dy + 82, 1, p.caution);
    }
    button("撤销", BtnStyle::Danger, RectF(dx + dw - 200, dy + dh - 52, 92, 34),
           CMD_DLG_CONFIRM);  // 复用 confirm 语义
    button("取消", BtnStyle::Standard, RectF(dx + dw - 100, dy + dh - 52, 84, 34),
           CMD_DLG_CANCEL);
  } else if (st.dialog.kind == DlgKind::DisarmHibernate) {
    // 从主页「撤销休眠」打开：与撤销唤醒同一套确认框。明确只撤休眠计划，
    // 不把同页的定时睡眠 / 唤醒计划一起撤掉。
    const auto pending = home_status::pending_hibernate(fc.schedules(), now_ms());
    fill_rounded_safe(gfx, RectF(dx + 28, dy + 26, 44, 44), p.caution_soft, 22);
    draw_icon(gfx, icons::POWER, dx + 50, dy + 48, 22, p.caution);
    draw_text(gfx, pending.count > 1 ? "撤销全部休眠计划？" : "撤销休眠计划？", dx + 84,
              dy + 30, 2, p.text_primary);
    draw_text(gfx,
              pending.count > 1
                  ? (std::to_string(pending.count) + " 条待执行的休眠计划将被取消，到点不会进入休眠。")
                  : "待执行的休眠计划将被取消，到点不会进入休眠。",
              dx + 84, dy + 56, 1, p.text_secondary);
    draw_text(gfx, "只撤销休眠计划，不影响睡眠与唤醒计划。", dx + 84, dy + 82, 1,
              p.text_tertiary);
    button("撤销", BtnStyle::Danger, RectF(dx + dw - 200, dy + dh - 52, 92, 34),
           CMD_DLG_CONFIRM);
    button("取消", BtnStyle::Standard, RectF(dx + dw - 100, dy + dh - 52, 84, 34),
           CMD_DLG_CANCEL);
  } else if (st.dialog.kind == DlgKind::ResetToday) {
    // 数据页「重置今日」确认框（3.43.0）。必须把「清什么 / 不清什么」写清楚：
    // 用户看到「重置」会担心把历史也一起清掉，而这里只清今天的按键与鼠标统计。
    fill_rounded_safe(gfx, RectF(dx + 28, dy + 26, 44, 44), p.caution_soft, 22);
    draw_icon(gfx, icons::TRASH, dx + 50, dy + 48, 22, p.caution);
    draw_text(gfx, "重置今日统计？", dx + 84, dy + 30, 2, p.text_primary);
    draw_text(gfx, "今天的按键次数与鼠标点击 / 轨迹将清零，此操作不可撤销。",
              dx + 84, dy + 56, 1, p.text_secondary);
    draw_text(gfx, "历史每日数据与历史总按键数保留。", dx + 84, dy + 82, 1, p.text_tertiary);
    button("重置", BtnStyle::Danger, RectF(dx + dw - 200, dy + dh - 52, 92, 34),
           CMD_DLG_CONFIRM);
    button("取消", BtnStyle::Standard, RectF(dx + dw - 100, dy + dh - 52, 84, 34),
           CMD_DLG_CANCEL);
  } else if (st.dialog.kind == DlgKind::Update) {
    const UpdateState& up = st.update;

    // 头部：图标 + 版本号 + 体积
    fill_rounded_safe(gfx, RectF(dx + 28, dy + 24, 44, 44), p.accent_subtle, 22);
    draw_icon(gfx, icons::DOWN, dx + 50, dy + 46, 22, p.accent);
    // 标题版本号：常态是「发现新版本」；安装前重拉发布记录发现云端已回滚到不高于本机时，
    // release 被换成那份记录（available 置假、错误行给出原因），标题必须跟着改口，
    // 否则会出现「发现新版本 3.21.1 / 当前 v3.21.2」这种自相矛盾的画面。
    draw_text(gfx,
              std::string(up.available ? "发现新版本 " : "云端最新版本 ") + up.release.version,
              dx + 84, dy + 28, 2, p.text_primary);
    std::string sub = std::string("当前 v") + DORMOUSE_VERSION;
    const std::string size_text = format_size(up.release.size);
    if (!size_text.empty()) sub += " · 安装包 " + size_text;
    draw_text(gfx, sub, dx + 84, dy + 54, 1, p.text_secondary);

    // 更新说明
    const float panel_x = dx + 28;
    const float panel_w = dw - 56;
    fill_rounded_safe(gfx, RectF(panel_x, dy + 88, panel_w, 92), p.control_alt, 6);
    if (up.release.notes.empty()) {
      draw_text(gfx, "本次发布未提供更新说明。", panel_x + 16, dy + 106, 1,
                p.text_tertiary);
    } else {
      const auto lines = wrap_text(up.release.notes, 1, panel_w - 32, 4);
      float ly = dy + 104;
      for (const auto& line : lines) {
        draw_text(gfx, line, panel_x + 16, ly, 1, p.text_secondary);
        ly += 20;
      }
    }

    // 状态行：进度 / 错误 / 说明 三选一
    const float status_y = dy + 192;
    if (up.installing) {
      const uint64_t done = updater::progress_done();
      const uint64_t total = updater::progress_total();
      std::string text = "正在下载…";
      if (total > 0) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "正在下载… %d%%（%s / %s）",
                      static_cast<int>(done * 100 / total), format_size(done).c_str(),
                      format_size(total).c_str());
        text = buf;
      }
      draw_text(gfx, text, panel_x, status_y, 1, p.text_secondary);
      const RectF track(panel_x, status_y + 24, panel_w, 8);
      fill_rounded_safe(gfx, track, p.control_alt, 4);
      if (total > 0 && done > 0) {
        float ratio = static_cast<float>(static_cast<double>(done) / static_cast<double>(total));
        if (ratio > 1.0f) ratio = 1.0f;
        fill_rounded_safe(gfx, RectF(track.x, track.y, track.w * ratio, track.h), p.accent, 4);
      }
    } else if (!up.error.empty()) {
      draw_text(gfx, ellipsize("升级失败：" + up.error, 1, panel_w), panel_x, status_y, 1,
                p.danger);
    } else {
      draw_text(gfx, "点击「立即升级」将自动下载并替换当前程序，完成后自动重启。",
                panel_x, status_y, 1, p.text_tertiary);
    }

    // 按钮：下载中两个都禁用（避免重复入队 / 关掉对话框丢失进度反馈）
    Button install;
    install.text = up.installing ? "升级中…" : "立即升级";
    install.icon = up.installing ? nullptr : icons::DOWN;
    install.style = BtnStyle::Accent;
    install.enabled = !up.installing;
    install.rect = RectF(dx + dw - 228, dy + dh - 52, 108, 34);
    draw_command_button(fc, install, CMD_UPDATE_INSTALL);

    Button later;
    later.text = "稍后";
    later.style = BtnStyle::Standard;
    later.enabled = !up.installing;
    later.rect = RectF(dx + dw - 112, dy + dh - 52, 84, 34);
    draw_command_button(fc, later, CMD_UPDATE_LATER);
  }
}

// ───────────────────────── 滚动条 ─────────────────────────

void draw_scrollbar(FrameContext& fc, const Layout& viewport, float scroll_offset,
                    float max_offset) {
  if (max_offset <= 0) return;
  const Palette& p = fc.palette();
  void* gfx = fc.gfx();

  const float track_h = viewport.h;
  float bar_h = track_h * track_h / (track_h + max_offset);
  if (bar_h < 24) bar_h = 24;
  const float track_y = viewport.y;
  const float thumb_y =
      track_y + (track_h - bar_h) * (scroll_offset / max_offset);
  fill_rounded_safe(gfx, RectF(viewport.x + viewport.w + 6, track_y, 6, track_h),
                    p.control_alt, 3);
  fill_rounded_safe(gfx, RectF(viewport.x + viewport.w + 6, thumb_y, 6, bar_h),
                    p.control_hover, 3);
}

}  // namespace gui
