// 「截图」页（3.23.0）：抓屏 / 元素识别 / 输出 / 行为 + 截图快捷键。
//
// 与设置页同一约定：传入的 page_layout 是**已减去滚动偏移**的布局副本，本函数只读它，
// 返回值是内容底部（同一滚动坐标系），供 on_paint 用 scroll_math::max_scroll() 算范围。
//
// 本页**不做任何系统调用**（除了取本地时间拼文件名预览）：
//   · DXGI 可用性探测在页面进场时由 screenshot_host::probe_dxgi 做一次（几十毫秒）；
//   · 抓屏、编码、贴图全部发生在按下「立即截图」之后。
#include "gui/pages.h"

#include <windows.h>  // SYSTEMTIME / GetLocalTime

#include "gui/edit_fields.h"

#include <algorithm>
#include <string>
#include <vector>

#include "gui/edit_fields.h"
#include "gui/hotkey_host.h"
#include "gui/icons.h"
#include "gui/screenshot_naming.h"
#include "gui/shot_toolbar.h"
#include "version.h"

namespace gui {
namespace {

// 宽字符 → UTF-8。文件名模板里虽然只有 ASCII，但**必须走正规转换**：
// `std::string(w.begin(), w.end())` 是逐字符窄化（wchar_t → char 截断），
// 对非 ASCII 是静默乱码，且 /W4 下会报 C4244。
std::string to_utf8(const std::wstring& w) {
  if (w.empty()) return std::string();
  const int n = ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0,
                                      nullptr, nullptr);
  if (n <= 0) return std::string();
  std::string s(static_cast<std::size_t>(n), '\0');
  ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr,
                        nullptr);
  return s;
}

// 一行「标签 + N 档分段选择器」。
struct OptionRow {
  const char* label;
  int first_slot;   // 命令槽位基址（slots 为空时按 first_slot + i 取）
  int count;
  int selected;
  std::vector<std::string> items;
  // 可选的显式槽位表：展示顺序与命令号顺序不一致时用（例如「极速/省内存/自动」）。
  std::vector<int> slots;
};

// 3.23.1：从「标签 + 几个独立格子」改成**分段选择器**（一个整轨 + 选中段填充）。
//
// 为什么改：独立格子的视觉是「每个格子都有自己的描边 + 圆角」，与旁边的按钮（浏览、立即截图）
// 长得一模一样 —— 用户第一眼会以为那是三个可以「点一下执行」的按钮，而不是「三选一」。
// 现在用设置页「主题」那一行的同一套 Segmented（整轨描边 + 选中段 accent 底），
// 语义立刻变成「当前选的是哪一档」。
void draw_option_row(FrameContext& fc, const OptionRow& row, float x, float y, float w,
                     const std::string& tooltip) {
  const Palette& p = fc.palette();
  draw_text(fc.gfx(), row.label, x, y, 0, p.text_primary, true, 40.0f);
  const float label_w = 110.0f;
  const float seg_w = std::max(w - label_w, 200.0f);
  const RectF seg_rect(x + label_w, y + 4.0f, seg_w, 32.0f);

  Segmented seg;
  seg.items = row.items;
  seg.selected = std::clamp(row.selected, 0, row.count - 1);
  seg.rect = seg_rect;
  // 悬停：命中表里是**全局 Cmd**，不是槽位号。3.23.7 修掉一个误高亮：
  // 原先直接拿 hover_cmd 与 row.first_slot（3/4/...）做区间比较，而左侧导航的 Cmd 恰好也是
  // 个位数（唤醒=3、截图=4…），于是「鼠标停在侧边导航上」会被算成某一行的第 0/1 格高亮。
  // 正确做法：先确认它属于截图页命令段，再换算成槽位，最后按 row.slots 反查格子下标。
  const int hover_cmd = static_cast<int>(fc.hover_id());
  seg.hover = -1;
  if (is_screenshot_page_command(hover_cmd)) {
    const int hover_slot = screenshot_page_slot_of(hover_cmd);
    for (int i = 0; i < row.count && i < static_cast<int>(row.items.size()); ++i) {
      const int slot = (i < static_cast<int>(row.slots.size())) ? row.slots[i] : row.first_slot + i;
      if (slot == hover_slot) {
        seg.hover = i;
        break;
      }
    }
  }

  const float cell_w = seg_w / static_cast<float>(std::max(row.count, 1));
  for (int i = 0; i < row.count && i < static_cast<int>(row.items.size()); ++i) {
    const int slot = (i < static_cast<int>(row.slots.size())) ? row.slots[static_cast<std::size_t>(i)]
                                                              : row.first_slot + i;
    fc.register_hit(RectF(seg_rect.x + static_cast<float>(i) * cell_w, seg_rect.y, cell_w,
                          seg_rect.h),
                    screenshot_page_cmd(slot), tooltip);
  }
  draw_segmented(fc.gfx(), seg);
}

// 一行「标签 + 说明 + 右侧开关」。返回卡片高度，调用方按返回值推进 y。
//
// 说明文字必须按「开关左侧可用宽度」折行，并让卡片高度随行数增长：
// 原先固定 48 高、说明不折行直接整段画出去，长文案会一路画到开关下面被盖住
// （「框选后在选区内滚动拼接成长图」这一行尤其明显）。
float draw_toggle_line(FrameContext& fc, float x, float y, float w, const char* label,
                       const char* desc, bool on, Cmd cmd) {
  const Palette& p = fc.palette();
  const float pad = 16.0f;
  const float desc_w = std::max(w - pad * 2.0f - kSwitchTrackW - 12.0f, 40.0f);
  std::vector<std::string> desc_lines;
  if (desc != nullptr && desc[0] != '\0') {
    desc_lines = wrap_text(desc, 5, desc_w, 3);
  }
  const float line_h = 16.0f;
  const float card_h =
      desc_lines.empty() ? 48.0f
                         : 24.0f + static_cast<float>(desc_lines.size()) * line_h + 8.0f;
  const RectF row(x, y, w, card_h);
  draw_card(fc.gfx(), row);
  draw_text(fc.gfx(), ellipsize(label, 0, desc_w), x + pad, y + 4, 0, p.text_primary);
  float dy = y + 24.0f;
  for (const auto& line : desc_lines) {
    draw_text(fc.gfx(), line, x + pad, dy, 5, p.text_tertiary);
    dy += line_h;
  }
  fc.register_hit(row, cmd);
  Switch sw;
  sw.on = on;
  sw.rect = RectF(x + w - 56, y + (card_h - kSwitchTrackH) * 0.5f, kSwitchTrackW, kSwitchTrackH);
  draw_switch(fc.gfx(), sw, fc.hover_id() == cmd ? BtnState::Hover : BtnState::Normal);
  return card_h;
}

// 截图快捷键的一行（与设置页那 4 行同一套交互与视觉，只是动作下标从 4 开始）。
void draw_hotkey_row(FrameContext& fc, int row, float x, float y, float w) {
  const Palette& p = fc.palette();
  const UiState& st = fc.state();
  const bool recording = st.settings.hotkey_recording == row;
  const RectF card(x, y, w, 44.0f);
  draw_card(fc.gfx(), card, 8.0f, recording);
  if (recording) draw_rounded_stroke(fc.gfx(), card, p.accent, 8.0f, 1.0f);

  const float pad = 16.0f;
  const float btn_w = 56.0f;
  const float gap = 6.0f;
  const float btn_y = y + 8.0f;
  const float clear_x = x + w - pad - btn_w;
  // 截图动作**只给键盘触发**：滚轮上/下对「截图」没有语义（用户 ALT+滚轮 想调音量，
  // 却拍到一张图，是明确的坏体验）。因此这一行只有「键盘」一个录制入口，宽度给足。
  const float key_x = clear_x - gap - btn_w * 2.0f;

  draw_text(fc.gfx(),
            ellipsize(hotkey_math::action_label(static_cast<hotkey_math::Action>(row)), 0, 96.0f),
            x + pad, y, 0, recording ? p.accent : p.text_primary, true, 44.0f);

  const float text_x = x + pad + 104.0f;
  const float text_w = std::max(key_x - gap - text_x, 0.0f);
  if (text_w > 24.0f) {
    std::string detail;
    Color detail_color = p.text_secondary;
    if (recording) {
      const uint8_t mods = st.settings.hotkey_recording_mods;
      detail = mods != 0 ? ("已按住：" + hotkey_math::mods_label(mods) + "，松开即完成")
                         : std::string(hotkey_math::recording_hint(
                               st.settings.hotkey_recording_trigger));
      detail_color = p.accent;
    } else {
      detail = hotkey_math::binding_label(st.settings.hotkey_bindings[row]);
      if (!st.settings.hotkey_bindings[row].is_set()) detail_color = p.text_disabled;
    }
    draw_text(fc.gfx(), ellipsize(detail, 5, text_w), text_x, y, 5, detail_color, true, 44.0f);
  }

  {
    const bool active = recording ? (st.settings.hotkey_recording_trigger == hotkey_math::Trigger::Key)
                                  : (st.settings.hotkey_bindings[row].trigger ==
                                     hotkey_math::Trigger::Key);
    Button btn;
    btn.text = "录制组合键";
    btn.style = active ? BtnStyle::Accent : BtnStyle::Standard;
    btn.tooltip = "点一下开始录制：直接在键盘上按下组合键即完成（Esc 取消）";
    btn.rect = RectF(key_x, btn_y, btn_w * 2.0f, 28.0f);
    draw_command_button(fc, btn, hotkey_row_cmd(row, kHotkeySlotTriggerKey));
  }
  Button clear_btn;
  clear_btn.text = "清除";
  clear_btn.style = BtnStyle::Subtle;
  clear_btn.rect = RectF(clear_x, btn_y, btn_w, 28.0f);
  draw_command_button(fc, clear_btn, hotkey_row_cmd(row, kHotkeySlotClear));
}

// 工具项 → 覆盖层图标 slot（与覆盖层 layout_toolbar 的映射一致）；Color/Thickness 返回 -1。
int toolbar_item_glyph_slot(shot_toolbar_config::ItemId id) {
  using shot_toolbar_config::ItemId;
  switch (id) {
    case ItemId::Pointer:
      return kOverlaySlotPointer;
    case ItemId::Undo:
      return kOverlaySlotUndo;
    case ItemId::Redo:
      return kOverlaySlotRedo;
    case ItemId::Clear:
      return kOverlaySlotClear;
    case ItemId::Close:
      return kOverlaySlotClose;
    case ItemId::Save:
      return kOverlaySlotSave;
    case ItemId::Pin:
      return kOverlaySlotPin;
    case ItemId::Copy:
      return kOverlaySlotCopy;
    default:
      break;
  }
  const int v = static_cast<int>(id);
  if (v >= static_cast<int>(ItemId::Rect) && v <= static_cast<int>(ItemId::Lens)) {
    return kOverlaySlotToolFirst + (v - 1);
  }
  return -1;  // Colors / Thickness
}

// 「工具栏」分组（3.42.0）：每个可配项一行——拖拽手柄 + 图标 + 名称 + 快捷键录制 + 显隐开关
// + 上移/下移。返回内容底部（同一滚动坐标系），并把每行矩形回填到 sc.toolbar_rows 供拖拽定位。
float draw_toolbar_config_section(FrameContext& fc, UiState& st, float x, float y, float w) {
  const Palette& p = fc.palette();
  void* gfx = fc.gfx();
  ScreenshotPageState& sc = st.screenshot;
  sc.toolbar_rows.clear();

  draw_text(gfx, "工具栏", x, y, 2, p.text_primary);
  y += 28;
  draw_text(gfx, "勾选显示、拖左侧手柄排序、点快捷键按钮录制组合键；普通截图与长截图共用这一套",
            x, y, 5, p.text_tertiary);
  y += 24;

  const int n = static_cast<int>(sc.toolbar.items.size());
  for (int i = 0; i < n; ++i) {
    shot_toolbar_config::Item& it = sc.toolbar.items[static_cast<std::size_t>(i)];
    const RectF row(x, y, w, 48.0f);
    draw_card(gfx, row, 8.0f, sc.toolbar_drag_index == i);
    sc.toolbar_rows.push_back(row);

    // 拖拽手柄
    const RectF handle(x + 6.0f, y + 8.0f, 26.0f, 32.0f);
    draw_text(gfx, "≡", handle.x + 4.0f, y, 7, p.text_tertiary, true, 48.0f);
    fc.register_hit(handle, toolbar_item_cmd(i, kToolbarSlotDrag), "按住拖动调整顺序");

    // 图标
    const float iconX = x + 34.0f;
    const int slot = toolbar_item_glyph_slot(it.id);
    if (slot >= 0) {
      shot_toolbar::draw_glyph(gfx, slot, RectF(iconX, y + 11.0f, 26.0f, 26.0f),
                               it.visible ? p.text_primary : p.text_disabled);
    } else {
      // 色板 / 线宽整块：画一个示意小方块即可。
      fill_rounded_safe(gfx, RectF(iconX, y + 16.0f, 20.0f, 16.0f),
                        it.visible ? p.accent_subtle : p.control_hover, 3.0f);
    }

    // 右侧控件从右往左摆：显隐开关 / ↓ / ↑ / 快捷键 / 清除。
    float right = x + w - 16.0f;
    const Cmd toggle_cmd = toolbar_item_cmd(i, kToolbarSlotToggle);
    Switch sw;
    sw.on = it.visible;
    sw.rect = RectF(right - kSwitchTrackW, y + (48.0f - kSwitchTrackH) * 0.5f, kSwitchTrackW,
                    kSwitchTrackH);
    fc.register_hit(RectF(right - kSwitchTrackW - 6.0f, y + 6.0f, kSwitchTrackW + 12.0f, 36.0f),
                    toggle_cmd, "显示 / 隐藏该按钮");
    draw_switch(gfx, sw, fc.hover_id() == toggle_cmd ? BtnState::Hover : BtnState::Normal);
    right -= kSwitchTrackW + 10.0f;

    Button dn;
    dn.text = "↓";
    dn.style = BtnStyle::Subtle;
    dn.rect = RectF(right - 26.0f, y + 10.0f, 26.0f, 28.0f);
    draw_command_button(fc, dn, toolbar_item_cmd(i, kToolbarSlotDown));
    right -= 30.0f;

    Button up;
    up.text = "↑";
    up.style = BtnStyle::Subtle;
    up.rect = RectF(right - 26.0f, y + 10.0f, 26.0f, 28.0f);
    draw_command_button(fc, up, toolbar_item_cmd(i, kToolbarSlotUp));
    right -= 30.0f;

    const bool is_section =
        (it.id == shot_toolbar_config::ItemId::Colors ||
         it.id == shot_toolbar_config::ItemId::Thickness);
    const bool recording = (sc.toolbar_record_index == i);
    if (!is_section) {
      const float recW = 118.0f;
      std::string rec_text;
      if (recording) {
        rec_text = sc.toolbar_record_mods != 0
                       ? ("已按住：" + hotkey_math::mods_label(sc.toolbar_record_mods))
                       : std::string("请按组合键…");
      } else {
        const std::string label = shot_toolbar_config::chord_label(it.shortcut);
        rec_text = label.empty() ? "设快捷键" : label;
      }
      Button rec;
      rec.text = rec_text;
      rec.style = recording ? BtnStyle::Accent : BtnStyle::Standard;
      rec.rect = RectF(right - recW, y + 10.0f, recW, 28.0f);
      draw_command_button(fc, rec, toolbar_item_cmd(i, kToolbarSlotRecord));
      right -= recW + 6.0f;
      if (it.shortcut.set()) {
        Button clr;
        clr.text = "×";
        clr.style = BtnStyle::Subtle;
        clr.rect = RectF(right - 22.0f, y + 12.0f, 22.0f, 24.0f);
        draw_command_button(fc, clr, toolbar_item_cmd(i, kToolbarSlotClearKey));
        right -= 26.0f;
      }
    } else {
      draw_text(gfx, "整块 · 位置键", right - 96.0f, y, 5, p.text_disabled, true, 48.0f);
      right -= 100.0f;
    }

    const float labelX = iconX + 32.0f;
    const float labelW = std::max(right - labelX - 8.0f, 40.0f);
    draw_text(gfx, ellipsize(shot_toolbar_config::item_label(it.id), 0, labelW), labelX, y, 0,
              it.visible ? p.text_primary : p.text_disabled, true, 48.0f);

    y += 52.0f;
  }

  // 拖拽落点指示线：松手前给出「将插入到这里」的反馈。
  if (sc.toolbar_drag_index >= 0 && sc.toolbar_drag_target >= 0 &&
      sc.toolbar_drag_target <= static_cast<int>(sc.toolbar_rows.size()) &&
      !sc.toolbar_rows.empty()) {
    const float line_y =
        (sc.toolbar_drag_target >= static_cast<int>(sc.toolbar_rows.size()))
            ? (sc.toolbar_rows.back().y + sc.toolbar_rows.back().h)
            : sc.toolbar_rows[static_cast<std::size_t>(sc.toolbar_drag_target)].y;
    fill_rounded_safe(gfx, RectF(x + 8.0f, line_y - 1.5f, w - 16.0f, 3.0f), p.accent, 1.5f);
  }

  Button reset;
  reset.text = "恢复默认工具栏";
  reset.style = BtnStyle::Subtle;
  reset.rect = RectF(x, y, 150.0f, 32.0f);
  draw_command_button(fc, reset, screenshot_page_cmd(kShotSlotToolbarReset));
  y += 40.0f;
  return y;
}

}  // namespace

// 「文件名模板」按钮的位置。避让矩形必须在画 EDIT 之前算出，而按钮在页面中部才画到 ——
// 把几何提成纯函数，开头算避让、中部摆按钮、末尾画列表共用一份，改布局时只改这里。
RectF template_button_rect_of(const Layout& page_layout) {
  // 到「文件名模板」卡片顶部的固定偏移：页头 66 + 失败行 26 + 快捷键标题 28 +
  // 总开关卡 56 + 4 行热键 4*52 + 间隔 8 + 抓屏标题 28 + 后端卡 48 + 说明 20 +
  // 诊断 18 + 原因 24 + 元素识别卡 48 + 间隔 8 + 输出标题 28 + 保存目录卡 64。
  const float y = page_layout.y + 66.0f + 26.0f + 28.0f + 56.0f +
                  static_cast<float>(kHotkeyScreenshotRowCount) * 52.0f + 8.0f + 28.0f +
                  48.0f + 20.0f + 18.0f + 24.0f + 48.0f + 8.0f + 28.0f + 64.0f;
  return RectF(page_layout.x + 16.0f + 110.0f, y + 6.0f, 124.0f, 32.0f);
}

// 展开列表的矩形。唯一真源：开头算避让、末尾画列表都用它，避免两处各写一份漂移。
RectF template_dropdown_box_of(const FrameContext& fc, const RectF& btn) {
  const int count = screenshot_naming::kTemplateCount;
  const float row_h = 30.0f;
  const float pad = 6.0f;
  const float dw = std::max(btn.w * 2.6f, 320.0f);
  const float dh = static_cast<float>(count) * (row_h + 2.0f) + pad * 2.0f;
  // 下方空间不够就向上展开（页面可滚动，不能让列表跑出可视区）。
  float dy = btn.y + btn.h + 4.0f;
  if (dy + dh > fc.client_h() - 8.0f) dy = btn.y - dh - 4.0f;
  return RectF(btn.x, dy, dw, dh);
}

float draw_page_screenshot(FrameContext& fc, UiState& st, const Layout& page_layout) {
  const Palette& p = fc.palette();
  const ScreenshotPageState& sc = st.screenshot;
  void* gfx = fc.gfx();
  const float l_x = page_layout.x;
  const float l_w = page_layout.w;
  float y = page_layout.y;
  // 「文件名模板」下拉按钮的位置：绘制时记下，页面最末再画展开项（保证盖在下方卡片上，
  // 命中表也是后注册优先 —— 展开项能盖住它覆盖区域的其它按钮）。
  RectF template_button_rect{};

  // 原生 EDIT 是独立子窗口，永远画在主窗口 GDI+ 画布之上 —— 自绘的下拉列表盖不住它。
  // 3.23.8：下拉展开期间，把**与列表矩形真正相交**的输入框让开（走 edit_fields 的
  // avoid_rect 机制）。不能用整页 / 整视口当避让矩形：那样列表向下展开时，上方根本没被
  // 盖住的「保存目录」输入框也会被收起，用户看到的就是「内容凭空消失」。
  // 判据要精确到列表自身矩形，就得在画 EDIT 之前先算出列表位置。
  if (sc.template_dropdown_open) {
    const RectF box = template_dropdown_box_of(fc, template_button_rect_of(page_layout));
    edit_fields::set_avoid_rect(box.x, box.y, box.w, box.h,
                                /*hide_focused=*/true);
  }

  // ── 页头 ──
  draw_text(gfx, "截图", l_x, y, 3, p.text_primary);
  draw_text(gfx, "抓屏、标注与贴图设置", l_x, y + 30, 1, p.text_tertiary);

  Button capture_btn;
  capture_btn.text = "立即截图";
  capture_btn.style = BtnStyle::Accent;
  capture_btn.tooltip = "按当前设置发起一次框选截图（默认快捷键 Ctrl+Alt+A）";
  capture_btn.rect = RectF(l_x + l_w - 112.0f, y + 18.0f, 112.0f, 36.0f);
  draw_command_button(fc, capture_btn, screenshot_page_cmd(kShotSlotCaptureNow));
  y += 66;

  // 上一次失败的原因：常驻一行、恒占位（跳版会让下方整块位移）。
  if (!sc.last_error.empty()) {
    draw_text(gfx, ellipsize("上次截图：" + sc.last_error, 5, l_w - 8), l_x, y, 5, p.danger);
  } else {
    draw_text(gfx, "全局快捷键默认关闭，需先打开下方「启用全局快捷键」才生效", l_x, y, 5,
              p.text_tertiary);
  }
  y += 26;

  // ── 快捷键 ──
  draw_text(gfx, "截图快捷键", l_x, y, 2, p.text_primary);
  y += 28;
  // 总开关也放在这里：它决定「这四个键到底响不响」，藏在设置页里就是「录了却不生效」的根源。
  // 与设置页那一个开关是**同一个状态**（st.settings.hotkey_enabled，生效值在 hotkey_host）。
  {
    const RectF row(l_x, y, l_w, 48.0f);
    draw_card(gfx, row);
    draw_text(gfx, "启用全局快捷键", l_x + 16, y + 4, 0, p.text_primary);
    std::string status;
    Color status_color = p.text_tertiary;
    if (!hotkey_host::running()) {
      status = "当前运行方式不支持全局快捷键";
      status_color = p.danger;
    } else if (!st.settings.hotkey_enabled) {
      status = "已关闭 · 下方录制的组合键不会生效";
      status_color = p.caution;
    } else if (!hotkey_host::register_error().empty()) {
      // 组合键被别的程序占了：会退回键盘钩子，但对管理员权限窗口无效 —— 必须说清。
      status = hotkey_host::register_error();
      status_color = p.caution;
    } else {
      // 键盘组合键走系统级注册（3.23.3），因此「能用」的判据是注册成功，而不是钩子在不在。
      // 钩子只负责滚轮类触发器（音量/亮度），这里仍然报一下它的状态。
      status = hotkey_host::keyboard_hook_installed()
                   ? "已启用 · 组合键已注册为系统热键（管理员窗口里也有效）"
                   : "已启用 · 系统热键已注册（滚轮钩子未装，仅影响滚轮类触发器）";
      status_color = p.accent;
    }
    draw_text(gfx, ellipsize(status, 5, l_w - 32 - kSwitchTrackW - 12), l_x + 16, y + 24, 5,
              status_color);
    fc.register_hit(row, kHotkeyToggleCmd);
    Switch sw;
    sw.on = st.settings.hotkey_enabled;
    sw.rect = RectF(l_x + l_w - 56, y + 14, kSwitchTrackW, kSwitchTrackH);
    draw_switch(gfx, sw, fc.hover_id() == kHotkeyToggleCmd ? BtnState::Hover : BtnState::Normal);
    y += 56;
  }
  for (int i = 0; i < kHotkeyScreenshotRowCount; ++i) {
    draw_hotkey_row(fc, kHotkeyScreenshotRowFirst + i, l_x, y, l_w);
    y += 52;
  }
  y += 8;

  // ── 抓屏 ──
  draw_text(gfx, "抓屏", l_x, y, 2, p.text_primary);
  y += 28;
  {
    const RectF card(l_x, y, l_w, 40.0f);
    draw_card(gfx, card);
    OptionRow row;
    // 3.23.3：命名与顺序照 sniplite 的「截屏方式」——极速（DXGI）在前、省内存（GDI）在后，
    // 「自动」留作第三档（= 先试极速、失败回退，且失败后 10 分钟内不再白等）。
    row.label = "抓屏方式";
    row.first_slot = kShotSlotBackendDxgi;  // 由 slots 覆盖实际命令号
    row.count = 3;
    row.slots = {kShotSlotBackendDxgi, kShotSlotBackendGdi, kShotSlotBackendAuto};
    row.selected = sc.backend == "gdi" ? 1 : (sc.backend == "dxgi" ? 0 : 2);
    row.items = {"极速（DXGI）", "省内存（GDI）", "自动"};
    constexpr auto kBackendHint = "极速模式空闲 30 秒后释放显卡设备缓存。省内存模式在多屏高分辨率下较慢。";
    draw_option_row(fc, row, l_x + 16, y, l_w - 32, kBackendHint);
    y += 48;
    // 代价说明（照 sniplite 的原文口径）：两档的取舍必须写在用户**点之前**能看到的位置。
    draw_text(gfx, kBackendHint, l_x + 16, y, 5, p.text_tertiary);
    y += 20;

    // 诊断两行：实际后端与耗时、回退真因。**真因必须原文展示** —— 这正是
    // 「选了 DXGI 却拿到 GDI 结果」时用户唯一能看懂的线索。
    std::string line1;
    Color color1 = p.text_tertiary;
    if (sc.diag_backend.empty()) {
      line1 = "还没有截过图，抓屏后端将在第一次截图时确定";
    } else {
      line1 = "上次抓屏：" + std::string(sc.diag_backend == "dxgi" ? "DXGI" : "GDI") + " · " +
              std::to_string(sc.diag_ms) + " ms · " + std::to_string(sc.diag_monitors) + " 块屏";
      color1 = p.text_secondary;
    }
    draw_text(gfx, ellipsize(line1, 5, l_w - 32), l_x + 16, y, 5, color1);
    y += 18;

    if (!sc.diag_note.empty()) {
      draw_text(gfx, ellipsize("回退原因：" + sc.diag_note, 5, l_w - 32), l_x + 16, y, 5, p.caution);
    } else if (!sc.dxgi_reason.empty()) {
      draw_text(gfx, ellipsize("DXGI 不可用：" + sc.dxgi_reason, 5, l_w - 32), l_x + 16, y, 5,
                p.caution);
    } else {
      draw_text(gfx, sc.dxgi_checked ? "DXGI 后端可用" : "DXGI 后端尚未探测", l_x + 16, y, 5,
                p.text_tertiary);
    }
    y += 24;
  }
  {
    const RectF card(l_x, y, l_w, 40.0f);
    draw_card(gfx, card);
    OptionRow row;
    row.label = "元素识别";
    row.first_slot = kShotSlotDetectFirst;
    row.count = kShotSlotDetectCount;
    row.selected = sc.detect_level;
    row.items = {"整窗", "控件", "元素（UIA）"};
    draw_option_row(fc, row, l_x + 16, y, l_w - 32,
                    "滚轮可在层级链里切换；「元素」档依赖 UI Automation，只对支持的软件有效");
    y += 48;
  }
  y += 8;

  // ── 输出 ──
  draw_text(gfx, "输出", l_x, y, 2, p.text_primary);
  y += 28;
  {
    const RectF card(l_x, y, l_w, 56.0f);
    draw_card(gfx, card);
    draw_text(gfx, "保存目录", l_x + 16, y, 0, p.text_primary, true, 56.0f);
    const float browse_w = 76.0f;
    const float edit_x = l_x + 16 + 110.0f;
    const float edit_w = std::max(l_w - 32.0f - 110.0f - browse_w - 8.0f, 120.0f);
    edit_fields::draw_frame(fc, "screenshot_save_dir", RectF(edit_x, y + 12.0f, edit_w, 32.0f));
    Button browse;
    browse.text = "浏览";
    browse.style = BtnStyle::Standard;
    browse.tooltip = "选择默认保存目录（留空 = 系统「图片」目录）";
    browse.rect = RectF(edit_x + edit_w + 8.0f, y + 12.0f, browse_w, 32.0f);
    draw_command_button(fc, browse, screenshot_page_cmd(kShotSlotBrowseDir));
    y += 64;
  }
  {
    // 文件名模板（3.23.6）：7 个并排格子在小窗口下会溢出卡片（最后一格被裁掉），
    // 改成**下拉按钮 + 同行预览**。7 个格子命令号保留为下拉项命令（见 ui_ids.h）。
    const RectF card(l_x, y, l_w, 44.0f);
    draw_card(gfx, card);
    draw_text(gfx, "文件名模板", l_x + 16, y, 0, p.text_primary, true, 44.0f);

    // 实时预览：用当前时间按所选模板生成一个文件名（不落盘，纯字符串）。
    SYSTEMTIME st_now{};
    ::GetLocalTime(&st_now);
    screenshot_naming::DateTime dt;
    dt.year = st_now.wYear;
    dt.month = st_now.wMonth;
    dt.day = st_now.wDay;
    dt.hour = st_now.wHour;
    dt.minute = st_now.wMinute;
    dt.second = st_now.wSecond;
    const std::wstring preview = screenshot_naming::with_extension(
        screenshot_naming::format(sc.name_template, dt),
        screenshot_naming::format_at(sc.format));
    const std::string preview_utf8 = to_utf8(preview);

    Button btn;
    btn.text = "模板 " + std::to_string(sc.name_template + 1) +
               (sc.template_dropdown_open ? "  ▴" : "  ▾");
    btn.style = BtnStyle::Standard;
    btn.tooltip = to_utf8(screenshot_naming::template_text(sc.name_template));
    btn.rect = template_button_rect_of(page_layout);
    draw_command_button(fc, btn, screenshot_page_cmd(kShotSlotTemplateDropdown));
    template_button_rect = btn.rect;

    const float preview_x = btn.rect.x + btn.rect.w + 14.0f;
    const float preview_w = std::max(l_x + l_w - 16.0f - preview_x, 60.0f);
    draw_text(gfx, ellipsize("预览：" + preview_utf8, 5, preview_w), preview_x, y, 5,
              p.text_tertiary, true, 44.0f);
    y += 52;
  }
  {
    const RectF card(l_x, y, l_w, 40.0f);
    draw_card(gfx, card);
    OptionRow row;
    row.label = "保存格式";
    row.first_slot = kShotSlotFormatFirst;
    row.count = kShotSlotFormatCount;
    row.selected = sc.format;
    row.items = {"PNG", "JPG", "BMP"};
    draw_option_row(fc, row, l_x + 16, y, l_w - 32, "PNG 无损但体积大；JPG 可调质量");
    y += 48;
  }
  {
    const RectF card(l_x, y, l_w, 44.0f);
    draw_card(gfx, card);
    // 标签与说明各占一行（不用 vcenter）：44 高的卡片里 vcenter 的标签会与 y+24 的说明压在一起。
    draw_text(gfx, "JPG 质量", l_x + 16, y + 4, 0, p.text_primary);
    draw_text(gfx, "仅 JPG 生效，PNG / BMP 忽略此项", l_x + 16, y + 23, 5, p.text_tertiary);

    Button minus;
    minus.text = "−";
    minus.style = BtnStyle::Standard;
    minus.rect = RectF(l_x + l_w - 172.0f, y + 8.0f, 36.0f, 28.0f);
    draw_command_button(fc, minus, screenshot_page_cmd(kShotSlotQualityMinus));

    Button plus;
    plus.text = "+";
    plus.style = BtnStyle::Standard;
    plus.rect = RectF(l_x + l_w - 52.0f, y + 8.0f, 36.0f, 28.0f);
    draw_command_button(fc, plus, screenshot_page_cmd(kShotSlotQualityPlus));

    const std::string value = std::to_string(sc.jpeg_quality);
    draw_text(gfx, value, l_x + l_w - 130.0f + (80.0f - measure_text(value, 6)) / 2,
              y + 8.0f, 6, p.text_primary, true, 28.0f);
    y += 52;
  }
  y += draw_toggle_line(fc, l_x, y, l_w, "复制到剪贴板时同时另存文件",
                        "开启后每次复制都会按上面的目录与模板落盘一份", sc.also_save,
                        screenshot_page_cmd(kShotSlotAlsoSave)) +
       8;
  y += 8;

  // ── 行为 ──
  draw_text(gfx, "行为", l_x, y, 2, p.text_primary);
  y += 28;
  y += draw_toggle_line(fc, l_x, y, l_w, "有选区时退出需确认",
                        "按 Esc 或点关闭时，若还没复制/保存会先问一次", sc.exit_ask,
                        screenshot_page_cmd(kShotSlotExitAsk)) +
       8;
  y += draw_toggle_line(
           fc, l_x, y, l_w, "框选后在选区内滚动拼接成长图",
           "框好选区后，把光标放在选区里滚动滚轮即进入长截图拼接，"
           "Enter 复制 / Ctrl+S 保存为 / Ctrl+T 贴图 / Esc 取消；不滚动就是普通截图",
           sc.long_on_scroll, screenshot_page_cmd(kShotSlotLongOnScroll)) +
       8;
  y += draw_toggle_line(fc, l_x, y, l_w, "长截图检测顶部固定区",
                        "页面滚动时固定在顶部的表头 / 工具条不再被重复拼进长图"
                        "（固定侧栏见下一项）",
                        sc.stitch_sticky_top, screenshot_page_cmd(kShotSlotStitchSticky)) +
       8;
  y += draw_toggle_line(fc, l_x, y, l_w, "长截图继承左右侧栏",
                        "把每行最左 / 最右的一窄条统一成首帧的样子，"
                        "避免侧栏高亮或独立滚动污染长图（默认关闭）",
                        sc.stitch_side_fixed, screenshot_page_cmd(kShotSlotStitchSide)) +
       8;
  y += draw_toggle_line(fc, l_x, y, l_w, "全屏程序在前台时让出热键",
                        "看视频 / 玩游戏时按截图键不会打断（默认关闭）", sc.block_fullscreen,
                        screenshot_page_cmd(kShotSlotBlockFullscreen)) +
       8;
  y += draw_toggle_line(fc, l_x, y, l_w, "贴图恒置顶",
                        "关闭后新贴图不置顶，仍可右键单张切换", sc.pin_top,
                        screenshot_page_cmd(kShotSlotPinTop)) +
       8;
  y += draw_toggle_line(fc, l_x, y, l_w, "贴图显示边框",
                        "鼠标移到贴图上时画一圈高亮边框（关闭后贴图完全干净）", sc.pin_border,
                        screenshot_page_cmd(kShotSlotPinBorder)) +
       8;
  {
    const RectF card(l_x, y, l_w, 56.0f);
    draw_card(gfx, card);
    draw_text(gfx, "让出热键的程序", l_x + 16, y, 0, p.text_primary, true, 56.0f);
    const float edit_x = l_x + 16 + 130.0f;
    const float edit_w = std::max(l_w - 32.0f - 130.0f, 160.0f);
    edit_fields::draw_frame(fc, "screenshot_block_apps", RectF(edit_x, y + 12.0f, edit_w, 32.0f));
    y += 64;
    draw_text(gfx, ellipsize("程序名用 | 分隔，例如：obs64.exe | game.exe", 5, l_w - 32),
              l_x + 16, y, 5, p.text_tertiary);
    y += 26;
  }
  y += 8;

  y += 8;

  // ── 工具栏（3.42.0）──
  y = draw_toolbar_config_section(fc, st, l_x, y, l_w);
  y += 8;

  // ── 页脚 ──
  draw_text(gfx, std::string("dormouse ") + DORMOUSE_VERSION + " · 截图来自本机抓屏，"
            "不联网",
            l_x, y, 5, p.text_tertiary);
  y += 24;

  // 展开的模板列表画在**最后**：它必须盖住下方卡片，且命中表后注册优先。
  // 不另开顶层窗口 —— 就地展开跟随页面滚动，也不用处理模态 / 焦点 / 关闭时机。
  if (sc.template_dropdown_open) {
    const int count = screenshot_naming::kTemplateCount;
    const float row_h = 30.0f;
    const float pad = 6.0f;
    // 与开头算避让矩形用的是同一个 helper —— 画在哪就避让到哪，绝不漂移。
    const RectF box = template_dropdown_box_of(fc, template_button_rect);
    const float dx = box.x;
    const float dy = box.y;
    const float dw = box.w;
    fill_rounded_safe(gfx, box, p.surface_card, 8.0f);
    draw_rounded_stroke(gfx, box, p.stroke_card, 8.0f);
    for (int i = 0; i < count; ++i) {
      const RectF row(dx + pad, dy + pad + static_cast<float>(i) * (row_h + 2.0f),
                      dw - pad * 2.0f, row_h);
      const Cmd cmd = screenshot_page_cmd(kShotSlotTemplateFirst + i);
      const bool selected = sc.name_template == i;
      fc.register_hit(row, cmd, to_utf8(screenshot_naming::template_text(i)));
      if (selected) {
        fill_rounded_safe(gfx, row, p.accent_subtle, 5.0f);
      } else if (fc.hover_id() == cmd) {
        fill_rounded_safe(gfx, row, p.control_hover, 5.0f);
      }
      const std::string label =
          "模板 " + std::to_string(i + 1) + "  " +
          ellipsize(to_utf8(screenshot_naming::template_text(i)), 5, row.w - 68.0f);
      draw_text(gfx, label, row.x + 10.0f, row.y, 5,
                selected ? p.accent : p.text_primary, true, row.h);
      if (selected) draw_text(gfx, "已选", row.x + row.w - 42.0f, row.y, 5, p.accent, true, row.h);
    }
  }

  return y;
}

}  // namespace gui
