// 显示与音量页：系统主音量 + 逐软件音量（可展开）→ 逐屏亮度 → 显示器开关 → 闲置检测
// → 待机阻止诊断。
//
// 与设置页一样，本页内容会超出可视高度，需要滚动：
// 传入的 page_layout 必须是「已减去滚动偏移」的布局副本，本函数只读它、不改写，
// 返回值是内容底部（同一滚动坐标系），供 on_paint 用 scroll_math::max_scroll 计算范围。
//
// 本页不做任何系统调用：真值由 display_host 工作线程读取（DDC/CI 单屏最长数百毫秒），
// 页面只画缓存值并把交互登记成命令 ID。唯一的「回写」是本帧各条滑块的轨迹矩形 ——
// 拖拽换算要用它（与 plans_visible_ids 同一约定：命中表与本字段同为上一帧产物）。
//
// 两张卡片的高度**不再是常数**：软件音量列表随会话数增长（展开后）、逐屏亮度随屏数增长。
// 高度与每行的 y 全部由 gui/display_page_math.h 的纯函数给出（绘制与命中同源，配单测），
// 行数只由数据条数决定，因此数据到达时不会把正在拖的那一行挪走（拖动值存在行里，
// 轨迹矩形取上一帧产物）。
#include "gui/pages.h"

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

#include "gui/bright_schedule_host.h"
#include "gui/commands.h"
#include "gui/display_page_math.h"
#include "gui/edit_fields.h"  // 闲置检测卡片的两个输入框（原生 EDIT 外框 + 摆放）
#include "gui/hotkey_host.h"  // 全局热键总开关 / 挂载状态（音量页、显示页各展示一份）
#include "gui/idle_watch.h"
#include "gui/slider_math.h"
#include "sound_lock_math.h"

namespace gui {

// 幅度条的条数与音频层的频段数必须是同一个数。几何侧现在直接取 sound_lock_math::kBandCount
// （display_page_math.h 已 include 它），这条断言只作为「别再把数字写回来」的绊线。
static_assert(display_page_math::kSoundLockBandCount == sound_lock_math::kBandCount,
              "幅度条条数与声音锁频段数不一致：改了一处必须同时改另一处");
// 档位分段控件的格数与档位数同理：少一格就有一个档位在界面上点不到。
static_assert(display_page_math::kSoundLockSpeedCells == sound_lock_math::kResponsePresetCount,
              "档位格数与声音锁档位数不一致：改了一处必须同时改另一处");
// 峰值灵敏度档位行同理（3.15.3）。
static_assert(display_page_math::kSoundLockPeakCells == sound_lock_math::kPeakSenseCount,
              "峰值灵敏度格数与档位数不一致：改了一处必须同时改另一处");

namespace {

// 卡片内边距与行高（逻辑单位，与其它页面同源）
constexpr float kPad = 16.0f;
constexpr float kRowH = 32.0f;
constexpr int kMaxDiagLines = 4;  // powercfg 输出展示行数上限

// 逐行几何与行模型的显式引入。刻意不用 `using namespace display_page_math;`：
// 那个头里也有 kRowH / kCardPad 等同名常量，整包引入会把本文件的 kRowH 变成「谁在前谁说话」
// 的隐蔽问题，逐条引入则一眼能看出用了哪些。
using display_page_math::Box;
using display_page_math::brightness_card;
using display_page_math::brightness_info_field_y;
using display_page_math::brightness_info_monitor_y;
using display_page_math::brightness_monitor_row_y;
using display_page_math::brightness_row;
using display_page_math::kRowGap;
using display_page_math::session_row;
using display_page_math::volume_card;
using display_page_math::volume_session_row_y;

RectF to_rect(const Box& b) { return RectF(b.x, b.y, b.w, b.h); }

// 行是否完整落在可视区内。页面可滚动，绘制有 GDI+ 裁剪而命中表没有：
// 滚出可视区的行若仍注册命中，就会在卡片外形成「看不见却能点」的死区。
//
// 判据必须取**视口**（fc.content_clip()，窗口坐标系，与 EDIT 子控件的 frame_visible 同一份），
// 不能取 page_layout：行的 y 已经是含滚动偏移的窗口坐标，而 page_layout.y + .h 这个「可视带
// 底边」等于「内容顶部 + 视口高度」—— 两者差着一个滚动量，于是这条判据实际等价于「内容里
// 距顶部超过一个视口高度的行一律不画」，与当前滚到哪儿无关。本页受它牵连的是**所有随内容
// 下移的行**（多音频会话 / 多显示器把「闲置检测」那张卡推下去之后，它的分段档位、两条输入
// 行与状态行会整体消失、命中一并失效，而卡片底色照常画）；性能监控页 3.20.1 报出的
// 「说明文字离上一行过远、掉进两张卡的缝里」就是同一处判据造成的，这里同步修掉。
bool row_visible(const FrameContext& fc, const Box& row) {
  const RectF& view = fc.content_clip();
  return row.y >= view.y && row.y + row.h <= view.y + view.h;
}

// 画一条滑块并登记命中（仅在完全可见时），同时把轨迹矩形回写给调用方（拖拽换算用）。
// 主音量、逐屏亮度、逐软件音量三条路径共用这一份几何，避免各写一遍。
// min/max 默认 0~100（三条既有路径都是百分比）；声音锁的响应速度滑块传的是毫秒区间，
// 因此多这两个参数 —— 区间不参与几何，只决定手柄位置，绘制与换算仍然同源。
// 不收 page_layout：可视性一律问 FrameContext（见 row_visible），少一个「两处各自解释
// 滚动」的机会。
void draw_page_slider(FrameContext& fc, void* gfx, const Box& box, int value, bool enabled,
                      bool dragging, Cmd cmd, RectF& track_out, float min_value = 0.0f,
                      float max_value = 100.0f) {
  Slider slider;
  slider.value = static_cast<float>(value);
  slider.min = min_value;
  slider.max = max_value;
  slider.enabled = enabled;
  slider.dragging = dragging;
  slider.rect = to_rect(box);

  if (!enabled || !row_visible(fc, box)) {
    // 不可用 / 不可见时清空轨迹：避免上一帧的矩形被拖拽换算误用。
    track_out = RectF();
    draw_slider(gfx, slider, BtnState::Disabled);
    return;
  }

  fc.register_hit(slider.rect, cmd);
  const auto track = slider_math::track_geometry(slider.rect.x, slider.rect.y, slider.rect.w,
                                                slider.rect.h, kSliderTrackH, kSliderHandleSize);
  track_out = RectF(track.x, track.y, track.w, track.h);
  const BtnState state =
      fc.hover_id() == cmd ? (dragging ? BtnState::Press : BtnState::Hover) : BtnState::Normal;
  draw_slider(gfx, slider, state);
}

// 右端读数：右对齐到读数列右缘，数字宽度变化时不推动滑块。
void draw_readout(void* gfx, const Box& box, const std::string& text, bool enabled,
                  const Palette& p) {
  const float w = measure_text(text, 5);
  draw_text(gfx, text, box.x + box.w - w, box.y, 5,
            enabled ? p.text_primary : p.text_disabled, true, box.h);
}

// 声音锁「响应速度」分段控件的显示项：文案取自 sound_lock_math::preset_label ——
// 与音频线程按同一份档位表工作，界面不可能出现「显示灵敏、实际按标准压」。
// 函数内 static：本页的表头档重绘是 20Hz，不能每帧构造一次字符串向量。
const std::vector<std::string>& sound_lock_speed_items() {
  static const std::vector<std::string> items = [] {
    std::vector<std::string> out;
    out.reserve(static_cast<size_t>(display_page_math::kSoundLockSpeedCells));
    for (int i = 0; i < display_page_math::kSoundLockSpeedCells; ++i) {
      out.emplace_back(sound_lock_math::preset_label(sound_lock_math::preset_at(i)));
    }
    return out;
  }();
  return items;
}

// 声音锁「峰值灵敏度」分段控件的显示项（3.15.3）：文案同样取自纯逻辑层的档位表，
// 界面不可能出现「显示保守、实际按激进压」。函数内 static：表头档重绘是 20Hz，
// 不能每帧构造一次字符串向量（与上面同款）。
const std::vector<std::string>& sound_lock_peak_items() {
  static const std::vector<std::string> items = [] {
    std::vector<std::string> out;
    out.reserve(static_cast<size_t>(display_page_math::kSoundLockPeakCells));
    for (int i = 0; i < display_page_math::kSoundLockPeakCells; ++i) {
      out.emplace_back(sound_lock_math::peak_sense_label(sound_lock_math::peak_sense_at(i)));
    }
    return out;
  }();
  return items;
}

std::string fmt_idle(int idle_ms) {
  if (idle_ms < 0) idle_ms = 0;
  const int seconds = idle_ms / 1000;
  const int h = seconds / 3600;
  const int m = (seconds % 3600) / 60;
  const int s = seconds % 60;
  char buf[64];
  if (h > 0) {
    std::snprintf(buf, sizeof(buf), "%d 小时 %d 分", h, m);
  } else if (m > 0) {
    std::snprintf(buf, sizeof(buf), "%d 分 %d 秒", m, s);
  } else {
    std::snprintf(buf, sizeof(buf), "%d 秒", s);
  }
  return buf;
}

// 步进按钮对（− / +，各 32×28，右对齐到 right）。滑块用于粗调，这两个按钮用于
// 精确微调（也照顾「按住拖不方便」的场景）。到两端后对应按钮不注册命中。
void draw_step_buttons(FrameContext& fc, float right, float y, Cmd down, Cmd up,
                       bool enabled, int value) {
  Button minus;
  minus.text = "−";
  minus.style = BtnStyle::Subtle;
  minus.enabled = enabled && value > 0;
  minus.rect = RectF(right - 72, y, 32, 28);
  draw_command_button(fc, minus, down);

  Button plus;
  plus.text = "+";
  plus.style = BtnStyle::Subtle;
  plus.enabled = enabled && value < 100;
  plus.rect = RectF(right - 36, y, 32, 28);
  draw_command_button(fc, plus, up);
}

// powercfg 输出按行切分，取前 max_lines 行非空内容；返回是否还有被折叠的行。
std::vector<std::string> head_lines(const std::string& text, size_t max_lines, bool& truncated) {
  std::vector<std::string> lines;
  truncated = false;
  size_t begin = 0;
  while (begin <= text.size() && lines.size() <= max_lines) {
    const size_t end = text.find('\n', begin);
    std::string line = text.substr(begin, end == std::string::npos ? std::string::npos
                                                                   : end - begin);
    // 去掉 \r 与首尾空白（powercfg 在 Windows 上输出 CRLF）
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
    size_t head = 0;
    while (head < line.size() && line[head] == ' ') ++head;
    line = line.substr(head);
    if (!line.empty()) {
      if (lines.size() == max_lines) {
        truncated = true;
        break;
      }
      lines.push_back(line);
    }
    if (end == std::string::npos) break;
    begin = end + 1;
  }
  return lines;
}

// ───────────────────────── 屏幕信息字段块（3.18.0） ─────────────────────────
//
// 一行「字段：值」：字段名小号灰字定宽排成竖列，值正文色；超长按值列宽度截断。
// 字段名定宽是有意的：这些字段只有对齐成两列才读得下去，行对齐不齐会像一张草稿纸。
//
// 值被截断时**登记一个带 tooltip 的命中目标**（3.18.1）：硬件 ID、序列号、EDID 型号名
// 这几个字段普遍长过值列宽度，截断后用户就完全读不到内容了，而这几个恰恰是拿去搜
// 同型号/查保修的关键串。没有截断时不登记 —— 短值弹一个内容一样的气泡纯属打扰。
//
// tooltip_text 传 nullptr 表示「不登记」（短值）；命令号一格一个，见 ui_ids.h。
void draw_info_field(void* gfx, FrameContext& fc, float x, float w, float y,
                     const std::string& label, const std::string& value, Cmd tooltip_cmd,
                     const Palette& p) {
  constexpr int kSmall = 5;
  const float row_h = display_page_math::kBrightnessInfoRowH;
  draw_text(gfx, label, x, y, kSmall, p.text_tertiary, true, row_h);

  const float value_x = x + display_page_math::kBrightnessInfoLabelW;
  const float value_w = std::max(w - display_page_math::kBrightnessInfoLabelW, 0.0f);
  const bool truncated = measure_text(value, 0) > value_w;
  draw_text(gfx, ellipsize(value, 0, value_w), value_x, y, 0, p.text_secondary, true, row_h);

  if (truncated) {
    fc.register_hit(RectF(x, y, w, row_h), tooltip_cmd, value);
  }
}

// 空串 → 「未知」。见 display::MonitorInfo 的降级约定：查不到就是查不到，如实写出来，
// 不要拿设备名之类的东西凑数 —— 用户分不清「这就是型号」与「这是我们随便填的」。
std::string or_unknown(const std::string& value) {
  return value.empty() ? std::string("未知") : value;
}

// 屏幕信息的字段名（顺序即显示顺序，也是 kBrightnessInfoFieldRows 的下标顺序）。
// 单独放成一份具名常量而不是写在循环里按行号拼：新增字段时少一行就是界面上少一行，
// 而高度还按 kBrightnessInfoFieldRows 留着 —— 那样只会留下一段空白，比少一个字段更难排查。
constexpr const char* kBrightnessInfoFieldLabels[] = {
    "设备名称", "显示器型号", "制造商", "内部名称", "序列号",  "硬件 ID",
    "视频接口", "物理尺寸", "通信方式", "最大亮度", "归一化亮度", "HDR 状态",
};
constexpr int kBrightnessInfoFieldLabelCount =
    static_cast<int>(sizeof(kBrightnessInfoFieldLabels) / sizeof(kBrightnessInfoFieldLabels[0]));
// 字段名、字段值与卡片高度必须同一个数：少一个字段就是界面上少一行，而高度还按
// kBrightnessInfoFieldRows 留着 —— 那只会留下一段空白，比少一个字段更难排查。
static_assert(kBrightnessInfoFieldLabelCount == display_page_math::kBrightnessInfoFieldRows,
              "屏幕信息字段数必须与 kBrightnessInfoFieldRows 一致");
// 每个字段一个命令号（悬浮提示锚点），因此命令号算式的行数也要跟字段数一致。
static_assert(kMonitorInfoFieldRowCount == display_page_math::kBrightnessInfoFieldRows,
              "屏幕信息字段命令号的行宽必须与 kBrightnessInfoFieldRows 一致");

// 亮度通道的可读名。DDC/CI 那支注明 VCP 0x10：不同固件的档位位宽不一样（0~100 与
// 0~255 都存在），用户看到原始档位时需要知道该拿哪条通道去核对。
std::string method_text(const std::string& method) {
  if (method == "ddc") return "DDC/CI（VCP 0x10）";
  if (method == "wmi") return "WMI";
  return "不支持";
}

// HDR 状态的可读名。HDR 开启时补一句「本工具调节的是 SDR 亮度」——
// 不解释这一句，用户看到「亮度已拉满但画面还是暗」只会当成程序坏了。
std::string hdr_text(const std::string& hdr) {
  if (hdr == "开启") return "开启（本工具调节的是 SDR 亮度）";
  if (hdr == "关闭") return "关闭";
  return "不支持";
}

// 定时亮度表单的「目标屏」文案：只写屏名（按钮只有 128 宽，加前缀会被截成半个名字）。
// 找不到该下标时仍显示「屏 #N」而不是「全部屏」—— 后者会让用户以为选择已经丢了，
// 而实际只是这块屏当前没被枚举到（计划照常存在，执行时再兜底）。
std::string bright_target_text(const UiState& st, int monitor_index) {
  if (monitor_index < 0) return "全部屏";
  for (const auto& monitor : st.display.monitors) {
    if (monitor.index != monitor_index) continue;
    if (!monitor.name.empty()) return monitor.name;
    break;
  }
  return "屏 #" + std::to_string(monitor_index);
}

// 定时亮度表单的重复方式分段项。函数内 static：本页可能 20Hz 重绘，不能每帧构造一次
// 字符串向量（与 sound_lock_speed_items 同一个理由）。
const std::vector<std::string>& bright_repeat_items() {
  static const std::vector<std::string> items = [] {
    std::vector<std::string> out;
    out.reserve(static_cast<size_t>(kBrightPlanRepeatCount));
    for (int i = 0; i < kBrightPlanRepeatCount; ++i) {
      out.emplace_back(wake_repeat::display_name(wake_repeat::from_index(i)));
    }
    return out;
  }();
  return items;
}

// ───────────── 全局快捷键（音量页 / 显示页各自展示自己那几个动作） ─────────────
//
// 这两页原来都没有热键配置：音量与亮度的滚轮 / 组合键只能去「设置页」改，用户正在调音量
// 时想换个绑定还得跳页。现改为各自页面就地配置 —— 音量页管「音量上调/下调」，显示页管
// 「亮度上调/下调」，总开关与每格步进是**同一份全局状态**（声音锁 / 屏幕信息等页内控件
// 也是这个路子：显示在各自页面，但读写的是同一份 UiState），录到哪页就改哪页，状态一致。
//
// 交互与设置页原实现完全一致：三个触发器按钮本身就是录制入口（点一下 = 绑成该触发器并
// 开始录，再点同一个取消）；按钮从右往左排，窗口最窄（760）时先压中间的绑定文案。

// 总开关行 + 代价 / 挂载状态。关闭时一个钩子都不装、开销为 0，这一点必须在用户**点之前**
// 就看见；挂载失败也要如实画出来，否则「开关显示开着、按了没反应」只会被当成软件坏了。
float draw_hotkey_master(FrameContext& fc, float x, float y, float w) {
  const Palette& p = fc.palette();
  const UiState& st = fc.state();
  void* gfx = fc.gfx();
  float yy = y;

  RectF sw_row(x, yy, w, 44);
  draw_card(gfx, sw_row);
  draw_text(gfx, "启用全局快捷键", x + 16, yy + 6, 0, p.text_primary);
  draw_text(gfx, "开启后可在任意软件上直接调节音量与屏幕亮度", x + 16, yy + 24, 5,
            p.text_tertiary);
  fc.register_hit(sw_row, kHotkeyToggleCmd);
  Switch sw;
  sw.on = st.settings.hotkey_enabled;
  sw.rect = RectF(x + w - 56, yy + 12, kSwitchTrackW, kSwitchTrackH);
  draw_switch(gfx, sw, fc.hover_id() == kHotkeyToggleCmd ? BtnState::Hover : BtnState::Normal);
  yy += 52;

  const bool hk_on = st.settings.hotkey_enabled;
  const char* cost =
      hk_on ? "已开启：后台需监听全局滚轮/按键事件，CPU 占用极小（无输入时几乎为零）"
            : "默认关闭。开启后需在后台监听全局滚轮（及按键）事件，CPU 占用极小；"
              "关闭时不安装任何钩子，完全无开销";
  draw_text(gfx, ellipsize(cost, 5, w - 32), x + 16, yy, 5, hk_on ? p.caution : p.text_tertiary);
  yy += 20;

  std::string hk_status;
  Color hk_color = p.text_tertiary;
  if (!hotkey_host::running()) {
    hk_status = "当前运行方式不支持全局快捷键";
    hk_color = p.danger;
  } else if (!hk_on) {
    hk_status = "未启用 · 未安装任何钩子";
  } else if (hotkey_host::keyboard_hook_installed()) {
    hk_status = "已挂载 · 滚轮与键盘钩子均在监听";
    hk_color = p.accent;
  } else if (hotkey_host::mouse_hook_installed()) {
    hk_status = "已挂载 · 仅滚轮钩子在监听（没有绑定键盘触发）";
    hk_color = p.accent;
  } else {
    const std::string why = hotkey_host::last_error();
    hk_status = "挂载失败：" + (why.empty() ? std::string("未知原因") : why);
    hk_color = p.danger;
  }
  draw_text(gfx, ellipsize(hk_status, 5, w - 32), x + 16, yy, 5, hk_color);
  yy += 26;
  return yy - y;
}

// 一个动作行（音量 / 亮度这四个动作都同时支持滚轮上 / 滚轮下 / 键盘三种触发）。
float draw_hotkey_action_row(FrameContext& fc, int row, float x, float y, float w) {
  const Palette& p = fc.palette();
  const UiState& st = fc.state();
  void* gfx = fc.gfx();
  const bool recording = st.settings.hotkey_recording == row;
  const RectF card(x, y, w, 44);
  // 录制中的那一行整卡提亮（复用 draw_card 的 hover 层当「正在录」态）并加描边。
  draw_card(gfx, card, 8.0f, recording);
  if (recording) draw_rounded_stroke(gfx, card, p.accent, 8.0f, 1.0f);

  const float pad = 16.0f;
  const float btn_w = 56.0f;
  const float gap = 6.0f;
  const float btn_y = y + 8.0f;
  const float clear_x = x + w - pad - btn_w;
  const float key_x = clear_x - gap - btn_w;
  const float down_x = key_x - gap - btn_w;
  const float up_x = down_x - gap - btn_w;

  draw_text(gfx, hotkey_math::action_label(static_cast<hotkey_math::Action>(row)), x + pad, y, 0,
            recording ? p.accent : p.text_primary, true, 44.0f);

  // 绑定文案 / 录制提示。录制时显示「已按住：Alt，松开即完成」—— 用户必须能实时看到
  // 自己按没按上，否则会一直按住不松手（然后以为程序卡住）。
  const float text_x = x + pad + 64.0f;
  const float text_w = std::max(up_x - gap - text_x, 0.0f);
  if (text_w > 24.0f) {
    std::string detail;
    Color detail_color = p.text_secondary;
    if (recording) {
      const uint8_t mods = st.settings.hotkey_recording_mods;
      detail = mods != 0
                   ? ("已按住：" + hotkey_math::mods_label(mods) + "，松开即完成")
                   : std::string(hotkey_math::recording_hint(st.settings.hotkey_recording_trigger));
      detail_color = p.accent;
    } else {
      detail = hotkey_math::binding_label(st.settings.hotkey_bindings[row]);
      // 未设置是合法的中间状态（用户主动清掉的），用弱化色而不是报错色。
      if (!st.settings.hotkey_bindings[row].is_set()) detail_color = p.text_disabled;
    }
    draw_text(gfx, ellipsize(detail, 5, text_w), text_x, y, 5, detail_color, true, 44.0f);
  }

  struct TriggerBtn {
    int slot;
    float bx;
    hotkey_math::Trigger trigger;
    const char* text;
    const char* tip;
  };
  const TriggerBtn trigger_btns[] = {
      {kHotkeySlotTriggerUp, up_x, hotkey_math::Trigger::WheelUp, "滚轮上",
       "点一下：把该动作绑成「滚轮上」并开始录制"},
      {kHotkeySlotTriggerDown, down_x, hotkey_math::Trigger::WheelDown, "滚轮下",
       "点一下：把该动作绑成「滚轮下」并开始录制"},
      {kHotkeySlotTriggerKey, key_x, hotkey_math::Trigger::Key, "键盘",
       "点一下：改用键盘组合键触发，直接按下组合键即完成"},
  };
  for (const auto& tb : trigger_btns) {
    const bool active = recording ? (st.settings.hotkey_recording_trigger == tb.trigger)
                                  : (st.settings.hotkey_bindings[row].trigger == tb.trigger);
    Button btn;
    btn.text = tb.text;
    btn.style = active ? BtnStyle::Accent : BtnStyle::Standard;
    btn.tooltip = tb.tip;
    btn.rect = RectF(tb.bx, btn_y, btn_w, 28.0f);
    draw_command_button(fc, btn, hotkey_row_cmd(row, tb.slot));
  }
  Button clear_btn;
  clear_btn.text = "清除";
  clear_btn.style = BtnStyle::Subtle;
  clear_btn.tooltip = "取消该动作的快捷键";
  clear_btn.rect = RectF(clear_x, btn_y, btn_w, 28.0f);
  draw_command_button(fc, clear_btn, hotkey_row_cmd(row, kHotkeySlotClear));
  return 52.0f;
}

// 每格步进 + 恢复默认（同一行：左边标签 + 四格分段，右边一个按钮）。
// 「恢复默认」只复位 4 条绑定与步进，**不动总开关** —— 把用户明确打开的开关一起关掉
// 会让人以为功能坏了。
float draw_hotkey_step(FrameContext& fc, float x, float y, float w) {
  const Palette& p = fc.palette();
  const UiState& st = fc.state();
  void* gfx = fc.gfx();
  draw_card(gfx, RectF(x, y, w, 44));
  draw_text(gfx, "每格步进", x + 16, y, 0, p.text_primary, true, 44.0f);
  Button reset_btn;
  reset_btn.text = "恢复默认";
  reset_btn.style = BtnStyle::Standard;
  reset_btn.tooltip = "四个动作与步进回到出厂值（音量上/下 = Alt + 滚轮上/下，亮度未设置）";
  reset_btn.rect = RectF(x + w - 16 - 88, y + 8, 88, 28);
  draw_command_button(fc, reset_btn, kHotkeyResetCmd);

  const float seg_x = x + 16 + 64;
  // 四格均分剩余宽度，下限 4×48：比这更窄就压掉标签区，而不是让格子小到点不准。
  const float seg_w = std::max(reset_btn.rect.x - 8.0f - seg_x, 48.0f * 4);
  const float cell = seg_w / static_cast<float>(hotkey_math::kStepOptionCount);
  const int selected = hotkey_math::step_index_of(st.settings.hotkey_step_percent);
  const int hk_hover = static_cast<int>(fc.hover_id());
  Segmented step_seg;
  for (int i = 0; i < hotkey_math::kStepOptionCount; ++i) {
    step_seg.items.push_back(std::to_string(hotkey_math::step_option_at(i)) + "%");
  }
  // 脏配置已被归一，这里只是双保险：绝不留「一格都没选中」那种看起来像没生效的状态。
  step_seg.selected =
      selected >= 0 ? selected : hotkey_math::step_index_of(hotkey_math::kDefaultStepPercent);
  step_seg.hover = is_hotkey_step_cmd(hk_hover) ? hotkey_step_index_of(hk_hover) : -1;
  step_seg.rect = RectF(seg_x, y + 8, seg_w, 28);
  for (int i = 0; i < hotkey_math::kStepOptionCount; ++i) {
    fc.register_hit(RectF(seg_x + cell * static_cast<float>(i), y + 8, cell, 28),
                    hotkey_step_cmd(i));
  }
  draw_segmented(gfx, step_seg);
  return 52.0f;
}

// 一整段（标题 + 总开关 + first_row 起的 row_count 行 + 步进），返回占用高度。
float draw_hotkey_section(FrameContext& fc, float x, float y, float w, const char* title,
                          int first_row, int row_count) {
  const float top = y;
  draw_text(fc.gfx(), title, x, y, 2, fc.palette().text_primary);
  y += 28.0f;
  y += draw_hotkey_master(fc, x, y, w);
  for (int i = 0; i < row_count; ++i) y += draw_hotkey_action_row(fc, first_row + i, x, y, w);
  y += draw_hotkey_step(fc, x, y, w);
  return y - top;
}

}  // namespace

float draw_page_display(FrameContext& fc, UiState& st, const Layout& page_layout) {
  const Palette& p = fc.palette();
  const float l_x = page_layout.x;
  const float l_w = page_layout.w;
  void* gfx = fc.gfx();
  DisplayPageState& dp = st.display;
  float y = page_layout.y;
  const bool volume_only = st.page == Page::Volume;

  // ── 标题 ──
  draw_text(gfx, volume_only ? "音量" : "屏幕", l_x, y, 3, p.text_primary);
  draw_text(gfx, volume_only ? "系统音量、软件音量与声音锁"
                             : "屏幕亮度、显示器开关与闲置检测",
            l_x, y + 30, 1,
            p.text_tertiary);
  y += 56;

  // 固定高度的一行状态/错误提示：只在有内容时写字，不改变后续卡片位置。
  const int64_t now = now_ms();
  const std::string off_hint = monitor_off_hint(dp, now);
  if (!dp.error.empty()) {
    draw_text(gfx, ellipsize(dp.error, 5, l_w - 24), l_x, y, 5, p.danger);
  } else if (!off_hint.empty()) {
    // 息屏倒计时 / 已取消：就地反馈。主窗口可能被最小化到托盘，只靠 Toast 会看不见。
    draw_text(gfx, ellipsize(off_hint, 5, l_w - 24), l_x, y, 5,
              dp.monitor_off_pending ? p.caution : p.success);
  } else if (dp.refreshing) {
    draw_text(gfx, "正在读取设备当前状态…", l_x, y, 5, p.text_tertiary);
  } else {
    draw_text(gfx, "调整后立即生效；滑块拖动到目标值后松手才会下发", l_x, y, 5,
              p.text_tertiary);
  }
  y += 22;

  // ───────────────────────── 卡片一：系统音量 + 声音锁 + 软件音量（可展开） ─────────────────────────
  if (volume_only) {
  {
    const auto m = volume_card(dp.volume_expanded, static_cast<int>(dp.sessions.size()),
                               dp.sound_lock_on,
                               // 响应速度选在「自定义」档时，档位行下再展开两条滑块
                               //（只向下改变高度，不影响上面的频段行与门限红线）。
                               dp.sound_lock_preset == sound_lock_math::ResponsePreset::Custom);
    const RectF card(l_x, y, l_w, m.height);
    draw_card(gfx, card);
    draw_icon(gfx, icons::VOLUME, l_x + kPad + 9, y + m.header_y + 14, 16,
              dp.volume_ok ? p.accent : p.text_disabled);
    draw_text(gfx, "系统音量", l_x + kPad + 26, y + m.header_y, 0, p.text_primary);

    // 展开/收起（逐软件音量）。无音频端点时禁用：那种情况下列表必然是空的，
    // 让按钮可点只会得到一次「展开后什么都没有」的困惑。
    {
      constexpr float kExpandW = 104.0f;
      Button expand;
      expand.text = dp.volume_expanded ? "收起" : "软件音量";
      // CHEVRON 指向右（可展开），DOWN 指向下（已展开）—— 与「展开后内容在下方」一致。
      expand.icon = dp.volume_expanded ? icons::DOWN : icons::CHEVRON;
      expand.style = BtnStyle::Subtle;
      expand.enabled = dp.volume_ok;
      expand.rect = RectF(l_x + l_w - kPad - 96 - 8 - kExpandW, y + m.header_y, kExpandW, 28);
      draw_command_button(fc, expand, CMD_DISPLAY_VOLUME_EXPAND);
    }

    Button mute;
    mute.text = dp.muted ? "取消静音" : "静音";
    mute.style = dp.muted ? BtnStyle::Accent : BtnStyle::Standard;
    mute.enabled = dp.volume_ok;
    mute.rect = RectF(l_x + l_w - kPad - 96, y + m.header_y, 96, 28);
    draw_command_button(fc, mute, CMD_DISPLAY_MUTE_TOGGLE);

    // 显示值三级优先（拖动值 → 在途意图 → 设备真值）：松手后设备真值要等结果回来才更新，
    // 期间直接读 dp.volume 的话滑块与读数会先跳回旧值再跳到新值（就是那下「抽搐」）。
    const int volume = display_volume_shown(dp);
    const RectF row(l_x + kPad, y + m.slider_y, l_w - kPad * 2 - 44 - 76, kRowH);
    draw_page_slider(fc, gfx, Box{row.x, row.y, row.w, row.h}, volume, dp.volume_ok,
                     dp.volume_dragging, CMD_DISPLAY_VOL_SLIDER, dp.volume_track);
    draw_text(gfx, std::to_string(volume) + "%", row.x + row.w + 12, y + m.slider_y, 0,
              dp.volume_ok ? p.text_primary : p.text_disabled, true, kRowH);
    draw_step_buttons(fc, l_x + l_w - kPad, y + m.slider_y + 2, CMD_DISPLAY_VOL_STEP_DOWN,
                      CMD_DISPLAY_VOL_STEP_UP, dp.volume_ok, volume);

    if (dp.volume_ok) {
      draw_text(gfx, dp.muted ? "已静音（音量值保持不变）" : "调节的是默认播放设备的主音量",
                l_x + kPad, y + m.hint_y, 5, dp.muted ? p.caution : p.text_tertiary);
    } else {
      draw_text(gfx, "未检测到可用的音频播放设备，暂不支持调节", l_x + kPad, y + m.hint_y, 5,
                p.caution);
    }

    // ── 声音锁：开关行常驻（找不到开关的功能等于不存在）；开启后再画幅度条与门限红线 ──
    //
    // 这一行里有五种元素：图标（draw_icon 传的是**中心**）、标题（正文 13）、说明（小号 11）、
    // 门限读数（小号 11）、开关。它们的对齐基准必须**显式统一到行的垂直中心**：
    // draw_text 默认是「按字体自身行盒顶对齐」，13 号与小号 11 的行盒高度不同，照默认画出来
    // 标题就会比说明高几个像素（历史问题：看着像没对齐）。因此除图标外一律传
    // vcenter_in=true + line_h=kRowH，图标传行中心。
    {
      const bool on = dp.sound_lock_on;
      const float row_center_y = y + m.lock_y + kRowH * 0.5f;
      draw_icon(gfx, icons::SHIELD, l_x + kPad + 9, row_center_y, 16,
                on ? p.accent : p.text_disabled);
      draw_text(gfx, "声音锁", l_x + kPad + 26, y + m.lock_y, 0, p.text_primary, true, kRowH);

      Switch sw;
      sw.on = on;
      sw.enabled = true;
      sw.rect = RectF(l_x + l_w - kPad - display_page_math::kSwitchW,
                      y + m.lock_y + (kRowH - display_page_math::kSwitchH) * 0.5f,
                      display_page_math::kSwitchW, display_page_math::kSwitchH);

      // 门限读数紧贴开关左侧：只在开启时显示（关闭时它没有意义，还会把说明文字挤短）。
      float sub_right = sw.rect.x - 12.0f;
      if (on) {
        const std::string limit_text = "限度 " + std::to_string(dp.sound_lock_limit) + "%";
        const float limit_w = measure_text(limit_text, 5);
        draw_text(gfx, limit_text, sw.rect.x - 12.0f - limit_w, y + m.lock_y, 5,
                  p.text_secondary, true, kRowH);
        sub_right = sw.rect.x - 12.0f - limit_w - 12.0f;
      }

      const float sub_x = l_x + kPad + 26 + measure_text("声音锁", 0) + 12.0f;
      if (sub_right > sub_x) {
        const std::string sub = on ? "任一段超过红线就自动压低音量"
                                   : "开启后分频段检测并自动压低超限的声音";
        draw_text(gfx, ellipsize(sub, 5, sub_right - sub_x), sub_x, y + m.lock_y, 5,
                  p.text_tertiary, true, kRowH);
      }

      const Cmd toggle_cmd = CMD_DISPLAY_SOUND_LOCK_TOGGLE;
      if (row_visible(fc, Box{l_x + kPad, m.lock_y + y, l_w - kPad * 2, kRowH})) {
        // 命中取「文字 + 开关」整块（只点 40×20 的开关太考验手速，与设置页同一约定）。
        fc.register_hit(RectF(l_x + kPad + 26, y + m.lock_y,
                              sw.rect.x + sw.rect.w - (l_x + kPad + 26), kRowH),
                        toggle_cmd);
        draw_switch(gfx, sw, fc.hover_id() == toggle_cmd ? BtnState::Hover : BtnState::Normal);
      } else {
        draw_switch(gfx, sw, BtnState::Normal);
      }

      if (on) {
        // 传卡片顶边 y（页面可滚动，m 里的 y 都是卡片内相对值）
        const auto lock = sound_lock_layout(l_x + kPad, l_w - kPad * 2, y, m);
        const bool bar_visible = row_visible(fc, lock.limit_hit);

        BandMeter meter;
        for (int i = 0; i < display_page_math::kSoundLockBandCount; ++i) {
          meter.bars[i] = to_rect(lock.rows[i].bar);
          meter.values[i] = static_cast<float>(sound_lock::band_percent(dp.sound_lock_levels, i));
        }
        meter.limit_percent = dp.sound_lock_limit;
        meter.enabled = dp.sound_lock_available;
        meter.dragging = dp.sound_lock_dragging;
        draw_band_meter(gfx, meter);

        // 每条一行：「低频」+ 条 + 右端读数。三行的条 x/w 相同，红线因此对齐成一列。
        for (int i = 0; i < display_page_math::kSoundLockBandCount; ++i) {
          const display_page_math::SoundLockBandRow& band_row = lock.rows[i];
          if (!row_visible(fc, band_row.label)) continue;
          draw_text(gfx, sound_lock_math::band_label(static_cast<sound_lock_math::Band>(i)),
                    band_row.label.x, band_row.label.y, 0, p.text_secondary, true,
                    display_page_math::kSoundLockBandRowH);
          draw_readout(gfx,
                       Box{band_row.value.x, band_row.value.y, band_row.value.w,
                           display_page_math::kSoundLockBandRowH},
                       std::to_string(sound_lock::band_percent(dp.sound_lock_levels, i)) + "%",
                       dp.sound_lock_available, p);
        }

        // 轨迹是本帧绘制产物，供 window.cpp 的门限拖拽换算（与 volume_track 同一约定）。
        dp.sound_lock_bar = bar_visible ? to_rect(lock.bar) : RectF();
        // 拖动热区覆盖三条条所在的一列：在任意一行上按住都能拖门限。
        if (bar_visible) fc.register_hit(to_rect(lock.limit_hit), CMD_DISPLAY_SOUND_LOCK_LIMIT);

        // 状态行：文案与快捷面板共用一份（见 commands.cpp 的 sound_lock_status_text）。
        // 降级与限幅中的文案用 caution 色，其余是次要色。
        const bool warn = !dp.sound_lock_available ||
                          (dp.sound_lock_levels_seen && dp.sound_lock_levels.limiting);
        draw_text(gfx, ellipsize(sound_lock_status_text(dp), 5, l_w - kPad * 2), l_x + kPad,
                  y + m.lock_hint_y, 5, warn ? p.caution : p.text_tertiary, true,
                  display_page_math::kSoundLockHintH);

        // ── 响应速度（3.15.2）：一行档位 + 自定义时的两条滑块 ──
        // 位置刻意在状态行之下（几何见 display_page_math.h）：切档位、展开自定义都不会
        // 挪动上面三条频段行与门限红线 —— 那正是「拖到一半行换人」这类投诉的来源。
        if (row_visible(fc, lock.speed_label)) {
          draw_text(gfx, "响应速度", lock.speed_label.x, lock.speed_label.y, 0, p.text_secondary,
                    true, display_page_math::kSoundLockSpeedRowH);

          Segmented seg;
          seg.items = sound_lock_speed_items();
          seg.selected = sound_lock_math::preset_index(dp.sound_lock_preset);
          // 悬停格由页面换算（分段控件「一格一个命令」，命中表里没有它的 BtnState）。
          const int hover_id = static_cast<int>(fc.hover_id());
          seg.hover = is_display_sound_lock_speed_cmd(hover_id)
                          ? display_sound_lock_speed_index_of(hover_id)
                          : -1;
          seg.rect = to_rect(lock.speed_seg);
          for (int i = 0; i < display_page_math::kSoundLockSpeedCells; ++i) {
            if (!row_visible(fc, lock.speed_cells[i])) continue;
            fc.register_hit(to_rect(lock.speed_cells[i]),
                            display_sound_lock_speed_cmd(i));
          }
          draw_segmented(gfx, seg);
        } else {
          // 档位行滚出可视区：清掉两条滑块的轨迹，免得上一帧的矩形被拖拽换算误用
          // （与门限红线「没画过就不能拖」同一约定）。
          dp.sound_lock_attack_track = RectF();
          dp.sound_lock_recovery_track = RectF();
        }

        if (lock.custom_open) {
          const int values[2] = {dp.sound_lock_attack_ms, dp.sound_lock_recovery_ms};
          const bool dragging[2] = {dp.sound_lock_attack_dragging,
                                   dp.sound_lock_recovery_dragging};
          const Cmd cmds[2] = {CMD_DISPLAY_SOUND_LOCK_ATTACK, CMD_DISPLAY_SOUND_LOCK_RECOVERY};
          const char* labels[2] = {"压低响应", "恢复速度"};
          const float lo[2] = {static_cast<float>(sound_lock_math::kMinAttackMs),
                              static_cast<float>(sound_lock_math::kMinRecoveryMs)};
          const float hi[2] = {static_cast<float>(sound_lock_math::kMaxAttackMs),
                              static_cast<float>(sound_lock_math::kMaxRecoveryMs)};
          for (int i = 0; i < 2; ++i) {
            const display_page_math::SoundLockSpeedSliderRow& speed_row = lock.custom[i];
            RectF& track = (i == 0) ? dp.sound_lock_attack_track : dp.sound_lock_recovery_track;
            if (!row_visible(fc, speed_row.label)) {
              track = RectF();
              continue;
            }
            // 单位写进读数（「8 ms」）：滑块本身没有刻度，不写单位用户看不出这是毫秒。
            draw_text(gfx, labels[i], speed_row.label.x, speed_row.label.y, 0, p.text_secondary,
                      true, display_page_math::kSoundLockSpeedRowH);
            draw_page_slider(fc, gfx, speed_row.slider, values[i], true, dragging[i], cmds[i],
                            track, lo[i], hi[i]);
            draw_readout(gfx, speed_row.value, std::to_string(values[i]) + " ms", true, p);
          }
        }

        // ── 峰值灵敏度（3.15.3）：排在**整个响应速度块之后**（几何见 display_page_math.h）──
        // 这一行同样只向下生长：切档位 / 展开自定义都不会挪动上面的频段行、门限红线与响应速度行。
        if (row_visible(fc, lock.peak_label)) {
          draw_text(gfx, "峰值灵敏度", lock.peak_label.x, lock.peak_label.y, 0, p.text_secondary,
                    true, display_page_math::kSoundLockPeakRowH);

          Segmented seg;
          seg.items = sound_lock_peak_items();
          seg.selected = sound_lock_math::peak_sense_index(dp.sound_lock_peak_sense);
          // 悬停格与响应速度档位行同一套换算（命中表里没有分段控件的 BtnState）。
          const int peak_hover_id = static_cast<int>(fc.hover_id());
          seg.hover = is_display_sound_lock_peak_cmd(peak_hover_id)
                          ? display_sound_lock_peak_index_of(peak_hover_id)
                          : -1;
          seg.rect = to_rect(lock.peak_seg);
          for (int i = 0; i < display_page_math::kSoundLockPeakCells; ++i) {
            if (!row_visible(fc, lock.peak_cells[i])) continue;
            fc.register_hit(to_rect(lock.peak_cells[i]), display_sound_lock_peak_cmd(i));
          }
          draw_segmented(gfx, seg);
        }

        // 代价提示：常驻一行小字（恒占位、不跳版）。关闭时讲清「开启后会怎样」，
        // 开启后提醒当前确实在承担这个代价 —— 用户必须在**点之前**看得到它。
        // 文案由纯逻辑层产出（sound_lock_math::peak_sense_cost_hint），界面不自写一份措辞。
        if (row_visible(fc, lock.peak_hint)) {
          const bool peak_off = dp.sound_lock_peak_sense == sound_lock_math::PeakSense::Off;
          draw_text(gfx,
                    ellipsize(sound_lock_math::peak_sense_cost_hint(dp.sound_lock_peak_sense), 5,
                              lock.peak_hint.w),
                    lock.peak_hint.x, lock.peak_hint.y, 5,
                    peak_off ? p.text_tertiary : p.caution, true,
                    display_page_math::kSoundLockPeakHintH);
        }
      } else {
        dp.sound_lock_bar = RectF();
        dp.sound_lock_attack_track = RectF();
        dp.sound_lock_recovery_track = RectF();
      }
    }

    // ── 展开后的逐软件音量列表 ──
    if (dp.volume_expanded) {
      // 行状态与真值同步（正常情况下在 handle_display_result 里已对齐，这里兜底）。
      if (dp.session_tracks.size() != dp.sessions.size()) {
        dp.session_tracks.resize(dp.sessions.size());
      }

      if (m.rows == 0) {
        // 空态分三种，不能混为一谈：「还没读到」「确实没人在响」「根本读不到」。
        // 少了第一档，刚展开的那一瞬间会先闪一句「读取失败」再变成空态文案。
        const char* note = "正在读取软件音量列表…";
        if (dp.sessions_loaded) {
          note = dp.sessions_ok ? "当前没有正在播放声音的程序"
                                : "读取软件音量列表失败（无可用音频设备）";
        }
        draw_text(gfx, note, l_x + kPad, y + m.list_y, 5, p.text_tertiary, true,
                  display_page_math::kHintLineH);
      }

      const float row_x = l_x + kPad;
      const float row_w = l_w - kPad * 2;
      for (int i = 0; i < m.rows; ++i) {
        const float ry = y + volume_session_row_y(m, i);
        const auto boxes = session_row(row_x, row_w, ry);
        display_page_math::SessionRow& line = dp.sessions[static_cast<size_t>(i)];
        const std::string name =
            line.info.name.empty() ? ("程序 " + std::to_string(i + 1)) : line.info.name;
        const int shown = display_page_math::session_volume_shown(line);
        const bool muted = display_page_math::session_muted_shown(line);

        if (row_visible(fc, boxes.label)) {
          draw_text(gfx, ellipsize(name, 5, boxes.label.w), boxes.label.x, ry, 5,
                    muted ? p.text_disabled : p.text_secondary, true, kRowH);
        }

        const Cmd slider_cmd = display_volume_row_cmd(i, kDisplayVolumeRowSlotSlider);
        RectF& track = dp.session_tracks[static_cast<size_t>(i)];
        const bool row_ok = row_visible(fc, boxes.slider);
        draw_page_slider(fc, gfx, boxes.slider, shown, row_ok, line.drag_active, slider_cmd,
                         track);

        if (row_ok) {
          // 读数右对齐；静音时写「静音」而不是数字 —— 静音后音量值仍然有效，
          // 显示数字会让人以为它没生效。
          draw_readout(gfx, boxes.value, muted ? "静音" : (std::to_string(shown) + "%"), !muted, p);

          Switch sw;
          sw.on = muted;
          sw.enabled = true;
          sw.rect = to_rect(boxes.trailing);
          const Cmd mute_cmd = display_volume_row_cmd(i, kDisplayVolumeRowSlotMute);
          const bool hover = fc.hover_id() == mute_cmd;
          // 开关本体的热区偏小（40×20），向四周各放宽 4 像素：点上去更容易，
          // 且不会与右侧读数/左侧滑块热区重叠（行内还留着 8 像素间距）。
          fc.register_hit(RectF(sw.rect.x - 4, ry, sw.rect.w + 8, kRowH), mute_cmd);
          draw_switch(gfx, sw, hover ? BtnState::Hover : BtnState::Normal);
        }
      }

      if (m.overflow > 0) {
        draw_text(gfx, "另有 " + std::to_string(m.overflow) + " 个程序未列出（可先关闭其它程序）",
                  l_x + kPad, y + volume_session_row_y(m, m.rows - 1) + kRowH + kRowGap, 5,
                  p.text_tertiary, true, display_page_math::kHintLineH);
      }
    }
    y += m.height + 12;
  }
  // 音量快捷键：就地配置「音量上调/下调」的滚轮 / 组合键（原来只能去设置页改）。
  y += 8;
  y += draw_hotkey_section(fc, l_x, y, l_w, "音量快捷键",
                           static_cast<int>(hotkey_math::Action::VolumeUp), 2);
  }

  // ───────────────────────── 卡片二：屏幕亮度（逐屏一行） ─────────────────────────
  if (!volume_only) {
  {
    // 屏数取两份结果的较大者：采集在途时 monitor_info 还是空的，但屏数从 monitors
    // 已经拿得到 —— 这样展开瞬间算出的卡片高度与采到之后逐字相同，不会先塌再长。
    const int info_monitors =
        std::max(static_cast<int>(dp.monitors.size()), static_cast<int>(dp.monitor_info.size()));
    const auto m = brightness_card(static_cast<int>(dp.monitors.size()),
                                   dp.monitor_info_expanded, info_monitors);
    const RectF card(l_x, y, l_w, m.height);
    draw_card(gfx, card);
    draw_icon(gfx, icons::SUN_DIM, l_x + kPad + 9, y + 22, 13,
              dp.bright_ok ? p.accent : p.text_disabled);
    draw_text(gfx, "屏幕亮度", l_x + kPad + 26, y + 12, 0, p.text_primary);

    // 屏幕信息展开/收起（3.18.0）。与音量卡片的展开按钮同一形态：Subtle 风格、箭头
    // 指向「展开后内容在下方」。文案固定为「屏幕信息」——它描述的是这块卡片的内容本身，
    // 收起时并不会变成别的功能按钮，写成「收起」反而让人以为点它会收起到别的地方。
    {
      constexpr float kExpandW = 104.0f;
      Button info;
      info.text = "屏幕信息";
      info.icon = dp.monitor_info_expanded ? icons::DOWN : icons::CHEVRON_RIGHT;
      info.icon_size = 13.0f;  // 不超过旁边「屏幕信息」文字
      info.style = BtnStyle::Subtle;
      info.enabled = true;  // 一块屏都没有也允许展开：那时展示的是一条占位说明
      info.rect = RectF(l_x + l_w - kPad - 80 - 8 - kExpandW, y + 10, kExpandW, 28);
      draw_command_button(fc, info, CMD_DISPLAY_MONITOR_INFO_EXPAND);
    }

    Button refresh;
    refresh.text = dp.refreshing ? "读取中…" : "刷新";
    refresh.style = BtnStyle::Standard;
    refresh.enabled = !dp.refreshing;
    refresh.rect = RectF(l_x + l_w - kPad - 80, y + 10, 80, 28);
    draw_command_button(fc, refresh, CMD_DISPLAY_REFRESH);

    // 行状态与真值同步（正常情况下在 handle_display_result 里已对齐，这里兜底：
    // 行状态缺一条就会让「拖 A 屏写到 B 屏」，宁可多算一次也不留错位窗口）。
    if (dp.bright_rows.size() != dp.monitors.size()) {
      display_page_math::align_brightness_rows(dp.bright_rows, dp.monitors);
    }
    if (dp.bright_tracks.size() != dp.monitors.size()) {
      dp.bright_tracks.resize(dp.monitors.size());
    }

    if (m.rows == 0) {
      draw_text(gfx, dp.refreshing ? "正在读取各屏亮度…"
                                   : "未检测到显示器（远程桌面会话下通常如此）",
                l_x + kPad, y + m.first_row_y, 5, p.text_tertiary, true,
                display_page_math::kHintLineH);
    }

    const float row_x = l_x + kPad;
    const float row_w = l_w - kPad * 2;
    for (int i = 0; i < m.rows; ++i) {
      const float ry = y + brightness_monitor_row_y(m, i);
      const display::MonitorBrightness& monitor = dp.monitors[static_cast<size_t>(i)];
      const auto boxes = brightness_row(row_x, row_w, ry);
      // 取值走「在途意图优先」：松手后逐屏真值要等 DDC/WMI 写入结果（数百毫秒）才更新，
      // 直接用真值会让滑块先跳回旧值再跳到新值。
      const int percent = display_brightness_shown_at(dp, i);
      const bool ok = display::is_brightness_supported(monitor) && percent >= 0;
      const std::string name =
          monitor.name.empty() ? ("显示器 " + std::to_string(i + 1)) : monitor.name;

      if (row_visible(fc, boxes.label)) {
        draw_text(gfx, ellipsize(name, 5, boxes.label.w), boxes.label.x, ry, 5,
                  ok ? p.text_secondary : p.text_disabled, true, kRowH);
      }

      const Cmd cmd = display_bright_row_cmd(i);
      RectF& track = dp.bright_tracks[static_cast<size_t>(i)];
      const bool row_ok = row_visible(fc, boxes.slider);
      draw_page_slider(fc, gfx, boxes.slider, ok ? percent : 0, ok,
                       dp.bright_rows[static_cast<size_t>(i)].drag_active, cmd, track);
      if (row_ok) {
        draw_readout(gfx, boxes.value, ok ? (std::to_string(percent) + "%") : "不支持", ok, p);
      }
    }

    if (m.overflow > 0) {
      draw_text(gfx, "另有 " + std::to_string(m.overflow) + " 块屏未列出",
                l_x + kPad, y + brightness_monitor_row_y(m, m.rows - 1) + kRowH + kRowGap, 5,
                p.text_tertiary, true, display_page_math::kHintLineH);
    }

    // ── 屏幕信息展开块（3.18.0）──
    if (dp.monitor_info_expanded) {
      const float info_x = l_x + kPad;
      const float info_w = l_w - kPad * 2;

      if (dp.monitor_info.empty()) {
        // 一条都没采到时只画这一行，不画十行「未知」——后者看起来像「这块屏所有信息都
        // 读不到」，而实际只是这次采集还没回来（或根本没有显示器）。
        // 卡片高度此时仍按屏数留足（不跳版），只是那段空间暂时空着。
        draw_text(gfx,
                  dp.monitor_info_loading ? "正在读取屏幕信息…"
                                          : "未检测到显示器，无屏幕信息可显示",
                  info_x, y + m.info_y, 5, p.text_tertiary, true,
                  display_page_math::kHintLineH);
      } else {
        for (int i = 0; i < m.info_rows; ++i) {
          // 屏幕信息按 index 与亮度行配对；配不上（采集在途、或这块屏刚插上）就显示未知。
          const display::MonitorInfo* info = nullptr;
          for (const auto& candidate : dp.monitor_info) {
            if (candidate.index == i) {
              info = &candidate;
              break;
            }
          }
          const display::MonitorBrightness* bright =
              display_page_math::brightness_at(dp.monitors, i);

          const float block_y = y + brightness_info_monitor_y(m, i);
          const std::string title =
              info != nullptr && !info->device_name.empty()
                  ? info->device_name
                  : "显示器 " + std::to_string(i + 1);
          if (row_visible(fc,
                          Box{info_x, block_y, info_w, display_page_math::kBrightnessInfoTitleH})) {
            draw_text(gfx, ellipsize(title, 0, info_w), info_x, block_y, 0, p.text_primary, true,
                      display_page_math::kBrightnessInfoTitleH);
          }

          // 亮度三行（通道 / 上限 / 归一化）取页面已有的那份真值，不重读 DDC：
          // 同一块屏出现两个亮度来源时，数值不一致根本无从判断该信谁。
          const std::string method = bright != nullptr ? method_text(bright->method) : "未知";
          const std::string max_text =
              bright != nullptr ? std::to_string(bright->max) : std::string("未知");
          std::string normalized = "未知";
          if (bright != nullptr) {
            const int percent = display::brightness_percent(*bright);
            if (percent >= 0) {
              normalized = std::to_string(percent) + "%（档位 " + std::to_string(bright->level) +
                           " / " + std::to_string(bright->max) + "）";
            } else {
              normalized = "不支持";
            }
          }

          const std::string values[] = {
              info != nullptr ? or_unknown(info->device_name) : std::string("未知"),
              info != nullptr ? or_unknown(info->model_name) : std::string("未知"),
              info != nullptr ? or_unknown(info->manufacturer) : std::string("未知"),
              info != nullptr ? or_unknown(info->internal_name) : std::string("未知"),
              info != nullptr ? or_unknown(info->serial) : std::string("未知"),
              info != nullptr ? or_unknown(info->device_id) : std::string("未知"),
              info != nullptr ? or_unknown(info->connection) : std::string("未知"),
              info != nullptr ? display_page_math::monitor_size_text(info->width_cm,
                                                                     info->height_cm)
                              : std::string("未知"),
              method, max_text, normalized,
              info != nullptr ? hdr_text(info->hdr) : std::string("未知"),
          };
          for (int f = 0; f < display_page_math::kBrightnessInfoFieldRows; ++f) {
            const float fy = y + brightness_info_field_y(m, i, f);
            if (!row_visible(fc,
                             Box{info_x, fy, info_w, display_page_math::kBrightnessInfoRowH})) {
              continue;
            }
            draw_info_field(gfx, fc, info_x, info_w, fy, kBrightnessInfoFieldLabels[f],
                            values[f], monitor_info_field_cmd(i, f), p);
          }
        }

        if (m.info_overflow > 0) {
          draw_text(gfx, "另有 " + std::to_string(m.info_overflow) + " 块屏的屏幕信息未列出", info_x,
                    y + brightness_info_monitor_y(m, m.info_rows - 1) +
                        display_page_math::kBrightnessInfoBlockH,
                    5, p.text_tertiary, true, display_page_math::kHintLineH);
        }
      }
    }
    y += m.height + 12;
  }

  // ───────────────────────── 卡片三：定时亮度（3.22.0）─────────────────────────
  //
  // 计划只在程序运行时生效：到点由 kTimerUI 心跳判定并**入队** display_host 写入亮度，
  // 不做 RTC 唤醒、不补执行错过的时刻（补执行等于开机瞬间突然改亮度，比错过一次更糟）。
  {
    BrightScheduleUi& bs = st.bright_schedule;
    // 列表行缓存按修订号惰性重建（未变化时 O(1) 返回）。页面自己拼「重复 + 亮度 + 目标」
    // 会让静止页面每帧都分配一次字符串，与 3.12.3 那轮省电优化同一个取向。
    bright_schedule_host::rebuild_rows(st);

    const auto bm = display_page_math::bright_schedule_card(
        l_x, y, l_w, static_cast<int>(bs.rows.size()), bs.form_open);
    draw_card(gfx, RectF(l_x, y, l_w, bm.height));
    draw_icon(gfx, icons::SUNRISE, l_x + kPad + 9, y + 22, 13,
              bs.form_open ? p.accent : p.text_secondary);
    draw_text(gfx, "定时亮度", l_x + kPad + 26, y + 12, 0, p.text_primary);
    // 说明按「右侧还给新建按钮」的宽度截断：窄窗口下不压到按钮上。
    draw_text(gfx, ellipsize("到设定时刻自动调整亮度；仅程序运行时生效，错过的时刻不补执行", 5,
                             std::max(l_w - kPad * 2 - 150.0f, 80.0f)),
              l_x + kPad, bm.subtitle_y, 5, p.text_tertiary);

    Button add;
    add.text = bs.form_open ? "收起" : "新建";
    // 参照「刷新」按钮：常驻淡淡的底色（Standard），并去掉前置图标（用户要求）。
    add.icon = nullptr;
    add.style = BtnStyle::Standard;
    add.rect = to_rect(bm.new_button);
    draw_command_button(fc, add, CMD_DISPLAY_BRIGHT_PLAN_TOGGLE_FORM);

    if (bs.form_open) {
      const bool weekly =
          bs.repeat == wake_repeat::index_of(wake_repeat::Repeat::Weekly);

      // ── 第一行：时刻 + 选择 | 亮度 + % ──
      const bool row1 = row_visible(fc, bm.time_label);
      if (row1) {
        draw_text(gfx, "时刻", bm.time_label.x, bm.time_label.y, 5, p.text_tertiary, true,
                  bm.time_label.h);
        draw_text(gfx, "亮度", bm.percent_label.x, bm.percent_label.y, 5, p.text_tertiary, true,
                  bm.percent_label.h);
        draw_text(gfx, "%", bm.percent_unit.x, bm.percent_unit.y, 5, p.text_tertiary, true,
                  bm.percent_unit.h);
      }
      edit_fields::draw_frame(fc, "bright_plan_time", to_rect(bm.time_input));
      edit_fields::draw_frame(fc, "bright_plan_percent", to_rect(bm.percent_input));
      {
        Button pick;
        pick.text = "选择";
        pick.style = BtnStyle::Standard;
        pick.rect = to_rect(bm.time_pick);
        pick.tooltip = "打开时 / 分选择面板";
        draw_command_button(fc, pick, CMD_DISPLAY_BRIGHT_PLAN_PICK_TIME);
      }

      // ── 第二行：重复分段 | 重复次数 | 目标屏 ──
      const bool row2 = row_visible(fc, bm.repeat_label);
      if (row2) {
        draw_text(gfx, "重复", bm.repeat_label.x, bm.repeat_label.y, 5, p.text_tertiary, true,
                  bm.repeat_label.h);
      }
      if (row2) {
        Segmented seg;
        seg.items = bright_repeat_items();
        seg.selected = bs.repeat;
        seg.hover = is_bright_plan_repeat_cmd(static_cast<int>(fc.hover_id()))
                        ? bright_plan_repeat_index_of(static_cast<int>(fc.hover_id()))
                        : -1;
        seg.rect = to_rect(bm.repeat_seg);
        for (int i = 0; i < kBrightPlanRepeatCount; ++i) {
          fc.register_hit(RectF(bm.repeat_seg.x + static_cast<float>(i) * bm.repeat_cell_w,
                                bm.repeat_seg.y, bm.repeat_cell_w, bm.repeat_seg.h),
                          bright_plan_repeat_cmd(i));
        }
        draw_segmented(gfx, seg);
      }
      if (row2) {
        // 「重复次数」只在非一次性时出现（一次性的计划没有次数可言）；输入控件显隐由
        // edit_fields::update_visibility 同步，这里只画标签。
        if (bs.repeat != wake_repeat::index_of(wake_repeat::Repeat::Once)) {
          draw_text(gfx, "重复次数", bm.count_label.x, bm.count_label.y, 5, p.text_tertiary, true,
                    bm.count_label.h);
        }
        edit_fields::draw_frame(fc, "bright_plan_repeat_count", to_rect(bm.count_input));
      }
      if (row2) {
        Button target;
        target.text = bright_target_text(st, bs.target_monitor);
        // Standard 而不是 Subtle：Subtle 在这种深色卡片上几乎看不出边框，用户不会想到它可以点。
        target.style = BtnStyle::Standard;
        target.rect = to_rect(bm.target);
        target.tooltip = "点击切换目标屏：全部屏 → 各显示器 → 全部屏";
        draw_command_button(fc, target, CMD_DISPLAY_BRIGHT_PLAN_TARGET);
      }

      // ── 第三行：执行日期（每周勾选）。恒占位：非「每周」时画成禁用态，
      //    切换重复方式不会让卡片长高或变矮。──
      const bool row3 = row_visible(fc, bm.weekday_label);
      if (row3) {
        draw_text(gfx, "执行日期", bm.weekday_label.x, bm.weekday_label.y, 5,
                  weekly ? p.text_tertiary : p.text_disabled, true, bm.weekday_label.h);
        for (int wd = 0; wd < 7; ++wd) {
          const RectF cell(bm.weekday_label.x + bm.weekday_label.w +
                               display_page_math::kInnerGap +
                               static_cast<float>(wd) *
                                   (bm.weekday_cell_w +
                                    display_page_math::bright_card_layout::kWeekdayGap),
                           bm.weekday_y, bm.weekday_cell_w, bm.weekday_label.h);
          if (weekly) {
            draw_toggle_cell(fc, cell, bright_plan_weekday_cmd(wd), wake_repeat::weekday_label(wd),
                             (bs.weekdays & (1u << wd)) != 0);
          } else {
            // 非「每周」时不可点：这里的勾选只对每周模式有意义，可点会让人以为选了就生效。
            draw_rounded_stroke(gfx, cell, p.stroke_control, 4);
            const std::string label = wake_repeat::weekday_label(wd);
            draw_text(gfx, label, cell.x + (cell.w - measure_text(label, 5)) / 2.0f, cell.y, 5,
                      p.text_disabled, true, cell.h);
          }
        }
      }

      // ── 第四行：错误文案 + 保存 / 取消 ──
      if (!bs.error.empty()) {
        draw_text(gfx, ellipsize(bs.error, 5, bm.error_w), bm.error_x, bm.error_y, 5, p.danger,
                  true, 18.0f);
      }
      {
        Button save;
        save.text = "保存";
        save.style = BtnStyle::Accent;
        save.rect = to_rect(bm.save);
        draw_command_button(fc, save, CMD_DISPLAY_BRIGHT_PLAN_SAVE);
        Button cancel;
        cancel.text = "取消";
        cancel.style = BtnStyle::Standard;
        cancel.rect = to_rect(bm.cancel);
        draw_command_button(fc, cancel, CMD_DISPLAY_BRIGHT_PLAN_CANCEL);
      }
    }

    // ── 计划列表 ──
    for (int i = 0; i < bm.rows; ++i) {
      const float ry = display_page_math::bright_schedule_row_y(bm, i);
      const auto boxes = display_page_math::bright_schedule_row(l_x + kPad, l_w - kPad * 2, ry,
                                                                bm.row_h);
      if (!row_visible(fc, boxes.time)) continue;
      const BrightScheduleUi::Row& row = bs.rows[static_cast<size_t>(i)];
      draw_text(gfx, row.time_text, boxes.time.x, ry, 0,
                row.active ? p.text_primary : p.text_disabled, true, bm.row_h);
      draw_text(gfx, ellipsize(row.detail, 5, boxes.detail.w), boxes.detail.x, ry, 5,
                row.active ? p.text_secondary : p.text_disabled, true, bm.row_h);
      const std::string next = row.active ? ("下次 " + row.next_text) : std::string("已结束");
      const float next_w = measure_text(next, 5);
      draw_text(gfx, next, boxes.next.x + boxes.next.w - next_w, ry, 5, p.text_tertiary, true,
                bm.row_h);
      Button remove;
      remove.text = "删除";
      remove.style = BtnStyle::Subtle;
      remove.rect = to_rect(boxes.action);
      remove.tooltip = "删除这条定时亮度计划";
      draw_command_button(fc, remove, bright_plan_row_cmd(i));
    }
    if (bm.rows == 0) {
      draw_text(gfx, "还没有计划：点右上角「新建」设一个到点自动调整的亮度", l_x + kPad,
                bm.list_y, 5, p.text_tertiary, true, display_page_math::kHintLineH);
    }

    y += bm.height + 12;
  }

  // ───────────────────────── 卡片四：显示器开关 ─────────────────────────
  {
    const RectF card(l_x, y, l_w, 84);
    draw_card(gfx, card);
    draw_text(gfx, "显示器", l_x + kPad, y + 12, 0, p.text_primary);

    Button off;
    // 息屏走单按钮状态机：第一次点击立即息屏，3 秒内再次点击同一按钮点亮。
    off.text = dp.monitor_off_pending
                   ? (std::to_string(monitor_off_remaining_seconds(dp, now)) + " 秒内点亮")
                   : "息屏";
    off.icon = icons::SUNSET;
    off.icon_size = 13.0f;  // 不超过旁边「息屏」文字
    off.style = BtnStyle::Standard;
    off.enabled = true;
    off.rect = RectF(l_x + kPad, y + 40, 132, 30);
    draw_command_button(fc, off, CMD_DISPLAY_MONITOR_OFF);
    draw_text(gfx, "息屏只关背光，3 秒内再点此按钮可点亮，不影响本机计划与唤醒定时器",
              l_x + kPad + 148, y + 40, 5,
              p.text_tertiary, true, 30);
    y += 96;
  }

  // ───────────────────────── 卡片四：闲置检测（3.19.0）─────────────────────────
  {
    auto& iw = st.idle_watch;
    const display_page_math::IdleCardMetrics im = display_page_math::idle_card(l_x, y, l_w);
    draw_card(gfx, RectF(l_x, y, l_w, im.height));
    draw_text(gfx, "闲置检测", l_x + kPad, y + im.title_y, 0, p.text_primary);
    draw_text(gfx, "键鼠闲置到设定时长后自动执行；播放音视频 / 全屏游戏期间不算闲置",
              l_x + kPad, y + im.subtitle_y, 5, p.text_tertiary);

    Segmented seg;
    for (int i = 0; i < idle_watch_math::kActionCount; ++i) {
      seg.items.push_back(idle_watch_math::action_segment_label(idle_watch_math::action_at(i)));
    }
    seg.selected = static_cast<int>(iw.action);
    const Cmd idle_hover = fc.hover_id();
    seg.hover = is_display_idle_action_cmd(static_cast<int>(idle_hover))
                    ? display_idle_action_index_of(static_cast<int>(idle_hover))
                    : -1;
    seg.rect = RectF(im.segments.x, im.segments.y, im.segments.w, im.segments.h);
    for (int i = 0; i < idle_watch_math::kActionCount; ++i) {
      fc.register_hit(RectF(im.segments.x + static_cast<float>(i) * im.segment_w,
                            im.segments.y, im.segment_w, im.segments.h),
                      display_idle_action_cmd(i));
    }
    draw_segmented(gfx, seg);

    // 闲置时长
    draw_text(gfx, "闲置时长（分钟，1~120）", l_x + kPad, im.minutes_label_y, 5,
              p.text_tertiary);
    edit_fields::draw_frame(fc, "idle_minutes", to_rect(im.minutes_input));
    Button apply_min;
    apply_min.text = "应用";
    apply_min.style = BtnStyle::Standard;
    apply_min.rect = to_rect(im.minutes_apply);
    draw_command_button(fc, apply_min, CMD_DISPLAY_IDLE_APPLY_MINUTES);

    // 调低目标：非「调低亮度」档时置灰，但仍占位（切档不许让卡片高度跳动）
    const bool dim_on = iw.action == idle_watch_math::Action::Dim;
    draw_text(gfx, "调低目标（%，0~50）", l_x + kPad, im.dim_label_y, 5,
              dim_on ? p.text_tertiary : p.text_disabled);
    edit_fields::draw_frame(fc, "idle_dim_percent", to_rect(im.dim_input));
    Button apply_dim;
    apply_dim.text = "应用";
    apply_dim.style = BtnStyle::Standard;
    apply_dim.enabled = dim_on;
    apply_dim.rect = to_rect(im.dim_apply);
    draw_command_button(fc, apply_dim, CMD_DISPLAY_IDLE_APPLY_DIM_PERCENT);

    // 状态行：恒占位一行，文案由 idle_watch 统一生成（含「静音视频检测不可用」的降级说明）
    const std::string status = idle_watch::status_line(st, now);
    draw_text(gfx, ellipsize(status, 5, l_w - kPad * 2),
              l_x + kPad, im.status_y, 5,
              iw.dimmed || iw.lock_pending ? p.text_secondary : p.text_tertiary, true, 18.0f);
    draw_text(gfx, "开启后每拍只读一次键鼠时间戳；确认闲置时才枚举音频会话或运行 powercfg",
              l_x + kPad, im.cost_y, 5, p.text_tertiary);

    y += im.height + 12;
  }

  // ───────────────────────── 卡片五：待机阻止诊断 ─────────────────────────
  {
    const RectF card(l_x, y, l_w, 190);
    draw_card(gfx, card);
    draw_text(gfx, "待机阻止诊断", l_x + kPad, y + 12, 0, p.text_primary);
    draw_text(gfx, "排查屏幕为何不自动关闭（powercfg /requests）", l_x + kPad,
              y + 34, 5, p.text_tertiary);

    Button run;
    run.text = dp.diagnose_pending ? "读取中…" : "运行诊断";
    run.style = BtnStyle::Standard;
    run.enabled = !dp.diagnose_pending;
    run.rect = RectF(l_x + l_w - kPad - 96, y + 10, 96, 28);
    draw_command_button(fc, run, CMD_DISPLAY_DIAGNOSE);

    float line_y = y + 60;
    if (dp.diagnose_pending) {
      // 采集前先留约 2 秒让键鼠静止，空闲时长才有意义；这期间明确提示用户不要操作。
      draw_text(gfx, "正在读取…请暂时不要使用鼠标或键盘（约 2 秒）", l_x + kPad, line_y, 0,
                p.caution);
    } else if (dp.diagnose_ok) {
      draw_text(gfx, "键鼠空闲 " + fmt_idle(dp.idle_ms), l_x + kPad, line_y, 0,
                p.text_secondary);
      line_y += 22;

      bool truncated = false;
      const auto lines = head_lines(dp.diagnose_requests, kMaxDiagLines, truncated);
      if (lines.empty()) {
        draw_text(gfx, "powercfg 未返回内容", l_x + kPad, line_y, 5, p.text_tertiary);
      } else {
        for (const auto& line : lines) {
          draw_text(gfx, ellipsize(line, 5, l_w - kPad * 2 - 8), l_x + kPad, line_y, 5,
                    p.text_secondary);
          line_y += 18;
        }
        if (truncated) {
          draw_text(gfx, "…输出较长，完整内容请在命令行执行 powercfg /requests",
                    l_x + kPad, line_y, 5, p.text_tertiary);
        }
      }
    } else {
      draw_text(gfx, "点击「运行诊断」查看当前有哪些请求阻止显示器关闭、",
                l_x + kPad, line_y, 5, p.text_tertiary);
      draw_text(gfx, "以及键鼠空闲时长（空闲时长久却仍亮屏，说明有程序在持有请求）。",
                l_x + kPad, line_y + 18, 5, p.text_tertiary);
    }
    y += 202;
  }

  // 亮度快捷键：就地配置「亮度上调/下调」的滚轮 / 组合键（原来只能去设置页改）。
  y += 8;
  y += draw_hotkey_section(fc, l_x, y, l_w, "亮度快捷键",
                           static_cast<int>(hotkey_math::Action::BrightnessUp), 2);

  }
  return y;
}

}  // namespace gui
