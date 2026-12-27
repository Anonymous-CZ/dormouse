// 输入控件（原生单行 EDIT）管理实现。钟点也是普通 EDIT 文本，靠页面的自绘面板选择。
#include "gui/edit_fields.h"

#include <memory>
#include <unordered_map>
#include <vector>

#include <commctrl.h>  // EM_SETMARGINS / EC_LEFTMARGIN（本模块只剩原生 EDIT）

#include "gui/dpi.h"
#include "gui/edit_math.h"
#include "gui/runtime.h"
#include "gui/theme.h"

namespace gui::edit_fields {

namespace {

// 3.15.0 起本模块只有一种控件：原生单行 EDIT（自由文本，含 "HH:MM" 钟点文本）。
// 原先的第二档「原生 DTP 时间选择器」（DATETIMEPICK_CLASS）已退役 —— 它不吃 WM_CTLCOLOREDIT，
// 深色主题下永远是一块白底输入框，且内边距 / 字体 / 边框都无法与自绘界面统一
// （详见 version.h 3.15.0 与 AGENTS.md「原生控件只剩 EDIT」那条）。
// 钟点改由页面上的时钟按钮弹出**自绘**面板来选（见 overlays.cpp 的 DlgKind::PickTime），
// 控件侧因此只剩「文本 ↔ 绑定」这一件事。
struct EditField {
  HWND hwnd = nullptr;
  WNDPROC orig_proc = nullptr;
  std::string* binding = nullptr;  // 指向 UiState 的字段，失焦时写回
  bool focused = false;            // 当前是否持有焦点（绘制层据此把描边换成主色）
  std::wstring placeholder;        // 占位提示（空 = 该字段没有提示；只有 Text 会用）
  bool text_empty = true;          // 上一次已知的空态，用于「空 ↔ 非空」翻转时整块重绘
  // 上一次下发的物理像素矩形 + 是否处于显示态。用来把 SetWindowPos/ShowWindow 变成
  // 「只在真的变化时才调用」：每帧无条件挪子窗口会让父窗口反复产生局部无效区。
  RECT last_rect{};
  bool placed = false;
};

// unordered_map 节点式存储：元素地址稳定，GWLP_USERDATA 里的指针不会失效。
std::unordered_map<std::string, std::unique_ptr<EditField>>& fields() {
  static std::unordered_map<std::string, std::unique_ptr<EditField>> map;
  return map;
}

// 浮层（提示气泡 / 自绘下拉）的避让矩形（逻辑单位，见 edit_fields.h 的说明）。
// 刻意用「4 个 float + valid」而不是复用 widgets.h 的 RectF：本文件已依赖 dpi/edit_math，
// 但没有必要为了一个矩形把绘制层的数据类型拉进来。
struct AvoidRect {
  float x = 0.0f;
  float y = 0.0f;
  float w = 0.0f;
  float h = 0.0f;
  bool valid = false;
  bool hide_focused = false;  // 浮层是主动展开的列表时，聚焦中的输入也要让开
};

AvoidRect& avoid_rect() {
  static AvoidRect r;
  return r;
}

bool rects_overlap(const AvoidRect& a, float x, float y, float w, float h) {
  if (!a.valid || a.w <= 0.0f || a.h <= 0.0f) return false;
  return x < a.x + a.w && a.x < x + w && y < a.y + a.h && a.y < y + h;
}

// 登记顺序（与 create() 的 defs 顺序一致）→ 语义名。
// 不能直接用 fields()：unordered_map 的遍历顺序不保证稳定，而「外框点击聚焦」的命令
// 是按下标编解码的（见 ui_ids.h 的 edit_frame_cmd），必须有一份确定的顺序表。
std::vector<std::string>& ordered_names() {
  static std::vector<std::string> names;
  return names;
}

// 输入控件字体：按 DPI 缩放的 Segoe UI。
// 进程级单例（有意泄漏，退出由系统回收），DPI 变化时由 rebuild_edit_font 重建
// 并重新下发到各控件。原实现从不下发字体，导致 4K 下 EDIT 文本仍按 96-DPI 字号
// 显示（比周围自绘文字明显偏小、发虚）。
//
// 3.9.7 起字号由 13 提到 15：与正文同号时，输入框里的数字（唤醒页的 6 / 07:30、设置页的
// 秒数、计划页的分钟数）夹在一排 13px 标签与 16px 小标题之间，最不显眼、扫读时最容易看漏。
// **约束**：控件高度由行高推导（edit_math::control_box = 行高 + 上下各 1px），而全 app 最矮的
// 输入框外框是 28（唤醒页与设置页都用 28；计划页/软件控制页是 30）。Segoe UI 实测行高：
// 13px → 17.3，15px → 20.0，16px → 21.3（96 DPI，随 DPI 线性放大）。因此 15px（控件 22）在
// 28 高的框里仍上下各留 3px，16px 也放得下；再往上就会顶到框沿，别越过 16。
// 3.15.0 起没有「时间选择器那一档」了：钟点也是普通 EDIT，用同一份留白与同一套行高换算。
const int kEditFontPx = 15;
HFONT g_edit_font = nullptr;

// 字体行高（逻辑单位）。垂直居中靠它把控件高度收到「一行字 + 上下各 1px」，
// 所以必须在建字体/换 DPI 时同步刷新（见 refresh_text_metrics）。
float g_edit_text_h = 0.0f;

// 输入控件在页面外框内的水平内缩：刚好避开外框 1px 描边与抗锯齿。
// 文字左内边距刻意不靠它给（那会让左侧多出点击死区），改由 EM_SETMARGINS 下发。
constexpr float kFrameInsetX = 2.0f;
// 控件高度 = 行高 + 上下各这么多像素的内部留白（原生 EDIT 文本贴顶绘制，
// 这点留白 + 整体居中才让文字视觉上落在框中央）。
constexpr float kControlVPad = 1.0f;
// 文字左右内边距（逻辑单位，下发时换算成物理像素）。
constexpr int kTextPadX = 8;

HFONT make_edit_font() {
  const int px = dpi::to_physical(static_cast<float>(kEditFontPx));
  return CreateFontW(px, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                     OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, DEFAULT_QUALITY,
                     DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
}

// 量当前字体的行高（物理像素 → 逻辑单位）。
// 退化（取不到 DC / 字体未建）时保留 0：edit_math::control_box 对行高 <= 0 有专门兜底
// （退化为占满框高），比在这里编一个近似值更可控。
void refresh_text_metrics() {
  g_edit_text_h = 0.0f;
  if (!g_edit_font) return;
  HDC dc = GetDC(nullptr);
  if (!dc) return;
  HGDIOBJ old = SelectObject(dc, g_edit_font);
  TEXTMETRICW tm{};
  if (GetTextMetricsW(dc, &tm)) {
    g_edit_text_h = dpi::to_logical(tm.tmHeight);
  }
  SelectObject(dc, old);
  ReleaseDC(nullptr, dc);
}

void apply_field_font(HWND h) {
  if (g_edit_font) {
    SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(g_edit_font), TRUE);
  }
  // 文字左右内边距。单行 EDIT 唯一有效的方式就是 EM_SETMARGINS —— EM_SETRECT 只对
  // 多行生效，而控件本身又不能靠「内缩后让文字偏移」来制造左内边距（那会留下点击死区）。
  // 它走的是控件客户区像素，不参与 GDI+ 世界变换，所以要换算成物理像素。
  const int pad = dpi::to_physical(static_cast<float>(kTextPadX));
  SendMessageW(h, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, MAKELONG(pad, pad));
}

// 配色画刷：明/暗各缓存一个。WM_CTLCOLOREDIT 在每次重绘输入框时都会来，
// 每次新建 GDI 对象会快速堆积（--paint-stress 就是用来抓这类泄漏的）。
HBRUSH g_brush_dark = nullptr;
HBRUSH g_brush_light = nullptr;

void delete_brushes() {
  if (g_brush_dark) {
    DeleteObject(g_brush_dark);
    g_brush_dark = nullptr;
  }
  if (g_brush_light) {
    DeleteObject(g_brush_light);
    g_brush_light = nullptr;
  }
}

HBRUSH brush_for_current_theme() {
  HBRUSH& slot = current_is_dark() ? g_brush_dark : g_brush_light;
  if (!slot) {
    const Color& c = current_palette().surface_card;
    slot = CreateSolidBrush(RGB(c.r, c.g, c.b));
  }
  return slot;
}

bool is_edit_hwnd(HWND child) {
  for (const auto& kv : fields()) {
    if (kv.second && kv.second->hwnd == child) return true;
  }
  return false;
}

// UTF-8 ↔ UTF-16
std::wstring to_wide(const std::string& s) {
  if (s.empty()) return std::wstring();
  const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()),
                                    nullptr, 0);
  std::wstring w(static_cast<std::size_t>(n), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), &w[0], n);
  return w;
}

std::string to_utf8(const std::wstring& w) {
  if (w.empty()) return std::string();
  const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                                    nullptr, 0, nullptr, nullptr);
  std::string s(static_cast<std::size_t>(n), '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), &s[0], n,
                      nullptr, nullptr);
  return s;
}

std::string read_text(HWND h) {
  const int len = GetWindowTextLengthW(h);
  if (len <= 0) return std::string();
  std::wstring w(static_cast<std::size_t>(len) + 1, L'\0');
  const int got = GetWindowTextW(h, &w[0], len + 1);
  w.resize(static_cast<std::size_t>(got > 0 ? got : 0));
  return to_utf8(w);
}

// 创建控件窗口。
// 刻意不带 WS_EX_CLIENTEDGE：那圈系统凹陷边就是用户说的「多层级立体效果」，
// 而且它会把页面画的圆角描边盖住。边框完全交给页面自绘（见 draw_frame）。
HWND create_field_window(HWND parent) {
  return CreateWindowExW(0, L"EDIT", L"", WS_CHILD | ES_AUTOHSCROLL, 0, 0, 10, 10, parent,
                         nullptr, nullptr, nullptr);
}

// 可视性判定：子控件不参与 GDI+ 裁剪，滚出可视区时必须隐藏（否则会飘到卡片外面）。
// draw_frame 与 place 共用同一判据 —— 「画在哪、点在哪、摆在拿」必须一致。
bool frame_visible(const FrameContext& fc, const RectF& rect) {
  const RectF& clip = fc.content_clip();
  return rect.y >= clip.y - 4 && rect.y + rect.h <= clip.y + clip.h + 4;
}

// 请求一次整窗重绘。
// 存在意义：子控件挪动/隐藏会让父窗口留下一块**局部**无效区，父窗口随后只重绘那一块；
// 而 Toast 与 tooltip 是画在整帧最后、且跟着 DC 的裁剪区走的覆盖层 —— 局部重绘时它们
// 落在无效区之外的部分会被裁掉，覆盖层就可能「缺一块」。几何变化本就低频（首次摆放 /
// 换页 / 表单开合 / 滚动），这里补一次整窗重绘把这类风险挡在门外。
void request_full_repaint() { runtime::invalidate(); }

int frame_index_of(const char* name) {
  const auto& names = ordered_names();
  for (std::size_t i = 0; i < names.size(); ++i) {
    if (names[i] == name) return static_cast<int>(i);
  }
  return -1;
}

// 占位提示自绘（不使用 EM_SETCUEBANNER）。
// 为什么不用系统的 cue banner：① 它的颜色固定取系统灰（COLOR_GRAYTEXT），跟不上深浅主题；
// ② 本程序没有启用 comctl32 v6 视觉样式，实测在经典 EDIT 上根本不显示。
//
// 时机与可见规则：
//  - 在原生过程画完背景与正文之后补画（此时控件非空就会提前返回）；
//  - **聚焦时不显示**（与系统 cue banner 的默认行为一致）：聚焦时提示文字会和光标抢同一个
//    起始位置，实测聚焦态的即时重绘还会把自绘内容抹掉，因此不做「聚焦也显示」的网页语义。
//    提示的作用本来就是「没进去看就知道该填什么」，聚焦后由光标与右侧的输入内容说明问题。
void paint_placeholder(HWND h, const EditField& e) {
  if (e.placeholder.empty() || e.focused || GetWindowTextLengthW(h) != 0) return;
  HDC dc = GetDC(h);
  if (!dc) return;
  RECT rc{};
  GetClientRect(h, &rc);
  // 左内边距与正文一致（正文内边距由 EM_SETMARGINS 下发），提示与输入的文字左端对齐。
  const int pad = dpi::to_physical(static_cast<float>(kTextPadX));
  rc.left += pad;
  rc.right -= pad;

  const int old_mode = SetBkMode(dc, TRANSPARENT);
  const Color& c = current_palette().text_tertiary;
  const COLORREF old_color = SetTextColor(dc, RGB(c.r, c.g, c.b));
  HGDIOBJ old_font = g_edit_font ? SelectObject(dc, g_edit_font) : nullptr;
  // DT_VCENTER：提示在控件内垂直居中（控件高度就是按字体行高收出来的，因此与正文高度一致）。
  DrawTextW(dc, e.placeholder.c_str(), -1, &rc,
            DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
  if (old_font) SelectObject(dc, old_font);
  SetTextColor(dc, old_color);
  SetBkMode(dc, old_mode);
  ReleaseDC(h, dc);
}

// EDIT 与 DTP 共用同一条子类化过程：两者都要「失焦写回 + 焦点描边 + 占位提示（仅 EDIT）」，
// 差别只在读值方式与要不要补画占位文字，故按运行期类型分支，不另起一份过程。
LRESULT CALLBACK field_proc(HWND h, UINT msg, WPARAM w, LPARAM l) {
  auto* e = reinterpret_cast<EditField*>(GetWindowLongPtrW(h, GWLP_USERDATA));
  if (e && e->orig_proc) {
    if (msg == WM_KEYDOWN && w == VK_TAB) {
      focus_next((GetKeyState(VK_SHIFT) & 0x8000) != 0);
      return 0;
    }
    if (msg == WM_KILLFOCUS && e->binding) {
      *e->binding = read_text(h);
    }
    if (msg == WM_SETFOCUS || msg == WM_KILLFOCUS) {
      // 焦点变化要重绘两处：① 父窗口的外框描边颜色（聚焦 = 主色）；② 控件自己 ——
      // 占位提示只在未聚焦时显示，失焦后必须重画才会重新出现。
      e->focused = (msg == WM_SETFOCUS);
      InvalidateRect(h, nullptr, TRUE);
      runtime::invalidate();
    }
    const LRESULT result = CallWindowProcW(e->orig_proc, h, msg, w, l);
    if (msg == WM_PAINT) {
      // 原生过程已完成背景 + 正文绘制（此时若控件非空，paint_placeholder 会自行跳过）。
      paint_placeholder(h, *e);
    }
    return result;
  }
  return DefWindowProcW(h, msg, w, l);
}

}  // namespace

void create(HWND parent, UiState& st) {
  struct EditDef {
    const char* name;
    std::string* binding;
    const char* cue;  // placeholder（UTF-8）；nullptr/空 = 不加提示
  };
  // cue 文案集中在「软件编辑」相关字段 + 「唤醒后保持清醒」的分钟数上（其余页面的输入框
  // 保持原样），措辞与各自的校验语义对齐：EXE 必须是存在的绝对路径、工作目录可留空、
  // 关闭超时必须 1~30 秒、保持清醒时长 0~720 分钟（0 = 关闭）。
  // 3.15.0 起两个钟点框（plan_time / wake_at）也能给提示了 —— 原先是 DTP，不支持 cue banner；
  // 现在是普通 EDIT，提示写「例如 07:30」正好对齐「HH:MM」这条全链路文本契约。
  const EditDef defs[] = {
      {"plan_countdown", &st.plan_center.countdown, nullptr},
      // 计划中心表单的「定点时刻」框：与 plan_countdown 是同位置的两个控件，按触发方式二选一显示
      // （「N 分钟后」只有文本输入承载得了，钟点现在两者都行，但倒计时仍固定用文本输入）。
      {"plan_time", &st.plan_center.time, "例如 07:30"},
      {"plan_repeat_count", &st.plan_center.repeat_count, "留空或 0 = 不限次数"},
      {"plan_label", &st.plan_center.label, nullptr},
      {"wake_hours", &st.wake_hours, nullptr},
      {"wake_at", &st.wake_at, "例如 07:30"},
      // 唤醒页的「重复次数」（3.14.0）：与计划中心同一个语义 —— 留空或 0 = 不限次数。
      // 提示语刻意只用「不限」两个字：这一格的输入框在唤醒页只有 64 宽，
      // 原先那句「留空或 0 = 不限」会被控件右缘裁掉后半句（看着像文字错位，3.15.1 修）。
      {"wake_repeat_count", &st.wake_repeat_count, "不限"},
      {"wake_keep_min", &st.settings.wake_keep_min_text, "0~720"},
      {"remind_lead", &st.settings.remind_lead_text, "0 或 5~600"},
      {"poll_interval", &st.settings.cloud_poll_interval_text, nullptr},
      {"push_interval", &st.settings.cloud_push_interval_text, nullptr},
      // 临时禁用鼠标 / 键盘（3.21.0）：卡片在设置页。提示语同样别超过控件宽度。
      {"input_lock_min", &st.input_lock.minutes_text, "1~120"},
      // 闲置检测（3.19.0）：卡片在显示页，长度上限写进提示语，别超过控件宽度
      // （超长提示会被控件右缘裁成半句，看着像文字错位，3.15.1 的教训）。
      {"idle_minutes", &st.idle_watch.minutes_text, "1~120"},
      {"idle_dim_percent", &st.idle_watch.dim_percent_text, "0~50"},
      // 定时亮度（3.22.0）：三个输入框都在显示页的同名卡片里。提示语压在控件宽度内
      //（时刻框 84 / 亮度框 64 / 次数框 64），超长会被右缘裁成半句。
      {"bright_plan_time", &st.bright_schedule.time, "例如 07:30"},
      {"bright_plan_percent", &st.bright_schedule.percent, "0~100"},
      {"bright_plan_repeat_count", &st.bright_schedule.repeat_count, "不限"},
      // 性能监控页（3.20.0）的四个阈值输入框。提示语写「0 = 关」而不是「0~150」：
      // 0 是这项判据的显式关闭值（与 idleMinutes 的 0 同一语义），控件宽度放得下。
      {"metrics_cpu_max", &st.metrics.cpu_max_text, "0 = 关"},
      {"metrics_gpu_max", &st.metrics.gpu_max_text, "0 = 关"},
      {"metrics_fan_max", &st.metrics.fan_max_text, "0 = 关"},
      {"metrics_notify_sec", &st.metrics.notify_sec_text, "5~300"},
      {"program_name", &st.programs_page.name, "例如：Steam 客户端"},
      {"program_executable_path", &st.programs_page.executable_path,
       "例如：C:\\Program Files\\App\\app.exe（必须真实存在）"},
      {"program_arguments", &st.programs_page.arguments, "可留空，多个参数用空格分隔"},
      {"program_working_directory", &st.programs_page.working_directory,
       "可留空，默认用 EXE 所在目录"},
      {"program_process_name", &st.programs_page.process_name,
       "例如：app.exe，用于识别与关闭进程"},
      {"program_window_title", &st.programs_page.window_title,
       "可留空，仅关闭软件时按标题筛选"},
      {"program_graceful_timeout", &st.programs_page.graceful_timeout, "1~30，默认 30"},
      {"pipeline_name", &st.programs_page.pipeline_draft.name, "例如：游戏启动后调整音量"},
      {"pipeline_node_value", &st.programs_page.node_value, nullptr},
      // 截图页（3.23.0）：保存目录与「让出热键的程序」。目录留空 = 系统「图片」目录，
      // 程序名以 `|` 分隔 —— 两条约定都写在页面下方的小字里（提示语放不进这么长的文案）。
      {"screenshot_save_dir", &st.screenshot.save_dir, "留空 = 系统「图片」目录"},
      {"screenshot_block_apps", &st.screenshot.block_apps, "例如：obs64.exe | game.exe"},
  };
  for (const auto& def : defs) {
    auto e = std::make_unique<EditField>();
    e->binding = def.binding;
    e->hwnd = create_field_window(parent);
    if (!e->hwnd) continue;
    // 初值直接写文本（钟点也是文本，"HH:MM" 即全链路契约）。
    SetWindowTextW(e->hwnd, to_wide(def.binding->c_str()).c_str());
    if (def.cue && *def.cue) e->placeholder = to_wide(def.cue);
    e->text_empty = (GetWindowTextLengthW(e->hwnd) == 0);
    // 先登记 USERDATA 再子类化：field_proc 首条消息即可取到自身
    SetWindowLongPtrW(e->hwnd, GWLP_USERDATA,
                      reinterpret_cast<LONG_PTR>(e.get()));
    e->orig_proc = reinterpret_cast<WNDPROC>(
        SetWindowLongPtrW(e->hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(field_proc)));
    ordered_names().push_back(def.name);
    fields()[def.name] = std::move(e);
  }
  // 一次性构建缩放字体并下发到所有控件（此前从不设字体，4K 下输入框文字偏小发虚）。
  if (!g_edit_font) g_edit_font = make_edit_font();
  refresh_text_metrics();
  for (auto& kv : fields()) {
    if (kv.second && kv.second->hwnd) apply_field_font(kv.second->hwnd);
  }
}

void teardown() {
  for (auto& kv : fields()) {
    if (kv.second && kv.second->hwnd && g_edit_font) {
      SendMessageW(kv.second->hwnd, WM_SETFONT, 0, TRUE);
    }
  }
  if (g_edit_font) {
    DeleteObject(g_edit_font);
    g_edit_font = nullptr;
  }
  g_edit_text_h = 0.0f;
  delete_brushes();
  ordered_names().clear();
  fields().clear();
}

void rebuild_edit_font() {
  if (g_edit_font) DeleteObject(g_edit_font);
  g_edit_font = make_edit_font();
  refresh_text_metrics();  // 行高随 DPI 变：垂直居中的输入，不同步会偏
  for (auto& kv : fields()) {
    if (kv.second && kv.second->hwnd) apply_field_font(kv.second->hwnd);
  }
}

void draw_frame(FrameContext& fc, const char* name, const RectF& rect) {
  const Palette& p = fc.palette();
  bool focused = false;
  const auto it = fields().find(name);
  if (it != fields().end() && it->second) focused = it->second->focused;

  const int index = frame_index_of(name);
  const bool visible = frame_visible(fc, rect);
  // 外框的三态描边：聚焦（主色）> 悬停（强描边）> 常态。
  // 悬停这一档是补的：输入框整框可点（点框内留白即聚焦），但原先只有聚焦才有视觉反馈，
  // 鼠标划过去完全看不出它可点，只能靠猜。
  const bool hovered =
      visible && index >= 0 && !focused && fc.hover_id() == edit_frame_cmd(index);
  draw_rounded_stroke(fc.gfx(), rect,
                      focused ? p.accent : (hovered ? p.stroke_strong : p.stroke_control), 4);
  // 控件内缩后，框内会空出 2px（横向）到数 px（纵向）的边距；原生控件的可点区域
  // 只有它自己的窗口矩形，那段边距就成了「点了没反应」的死区。这里把外框登记为命中
  // 目标补上，顺带得到「点整框即聚焦」的前端手感。
  // 不可见时不注册（与 draw_command_button 对禁用按钮的处理同理）：命中表里的目标会
  // 一直留到下一帧，滚出可视区的框仍注册就会聚焦到一个看不见的控件。
  if (visible && index >= 0) fc.register_hit(rect, edit_frame_cmd(index));
  place(fc, name, rect);
}

void place(FrameContext& fc, const char* name, const RectF& rect) {
  auto& map = fields();
  const auto it = map.find(name);
  if (it == map.end() || !it->second) return;
  EditField& e = *it->second;
  const HWND h = e.hwnd;

  // 模态弹层期间一律隐藏（3.14.1）：EDIT / DTP 是**真实子窗口**，永远画在自绘遮罩之上 ——
  // 计划中心表单里那个「数值 45」会直接压在「选择目标软件」弹层的标题上。弹层期间它们的
  // 点击命中本来就被模态屏蔽（window.cpp 的 is_dialog_command 判定），隐藏不损失任何操作能力。
  if (fc.state().dialog.is_open()) {
    if (e.placed) {
      ShowWindow(h, SW_HIDE);
      e.placed = false;
      request_full_repaint();
    }
    return;
  }

  // 被浮层（提示气泡 / 自绘下拉）覆盖时收起：子窗口画在自绘列表之上，不收起来就是
  // 「列表被输入框压住」。判据必须用本帧传进来的 rect（目标矩形，恒有效），不能依赖
  // e.last_rect —— 控件一旦被藏起来 placed = false，用 last_rect 判就会漏掉，下一帧
  // 又走下面的 SetWindowPos(SWP_SHOWWINDOW) 把它摆回来，形成「藏→摆→藏」的逐帧翻转；
  // 两条分支都 request_full_repaint 还会把 UI 拖成连续重绘。3.23.7 的下拉避让正是
  // 栽在这里：截图里「保存目录」输入框仍浮在列表上。
  // 提示气泡保留「聚焦例外」（用户正在打字，抽走比压住气泡一角更糟）；主动展开的
  // 下拉列表则 hide_focused=true，聚焦的输入框也要让开。
  if (rects_overlap(avoid_rect(), rect.x, rect.y, rect.w, rect.h) &&
      (avoid_rect().hide_focused || !e.focused)) {
    if (e.placed) {
      ShowWindow(h, SW_HIDE);
      e.placed = false;
      request_full_repaint();
    }
    return;  // 保持隐藏，不让下面的代码把它重新摆出来
  }

  // 子控件不参与 GDI+ 裁剪：滚出可视区时直接隐藏，避免飘到卡片外面
  if (!frame_visible(fc, rect)) {
    if (e.placed) {
      ShowWindow(h, SW_HIDE);
      e.placed = false;
      request_full_repaint();
    }
    return;
  }
  // 控件必须比外框小一圈，否则它会盖住页面画的圆角描边（原生 EDIT 是不透明的）。
  // 几何规则（水平内缩 / 按字体行高垂直居中 / 退化钳制成非负尺寸）是纯函数，
  // 见 gui/edit_math.h，由 test_edit_math 独立回归 —— 这些症状离屏截图看不出来。
  // 纵向留白：EDIT 只要 1px（文本贴顶绘制）。3.15.0 起没有第二档了（DTP 退役）。
  const auto box = edit_math::control_box(rect.x, rect.y, rect.w, rect.h, g_edit_text_h,
                                         kFrameInsetX, kControlVPad);
  // rect 是 FrameContext 的逻辑坐标；子控件是真实窗口，坐标需换算成物理像素。
  const int px = dpi::to_physical(box.x);
  const int py = dpi::to_physical(box.y);
  const int pw = dpi::to_physical(box.w);
  const int ph = dpi::to_physical(box.h);
  const int old_w = e.last_rect.right - e.last_rect.left;
  const int old_h = e.last_rect.bottom - e.last_rect.top;
  // 只在真的变化时才动子窗口：每帧无条件 SetWindowPos 会让父窗口反复产生局部无效区。
  const bool changed = !e.placed || e.last_rect.left != px || e.last_rect.top != py ||
                       old_w != pw || old_h != ph;
  if (changed) {
    SetWindowPos(h, nullptr, px, py, pw, ph,
                 SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    e.last_rect = RECT{px, py, px + pw, py + ph};
    e.placed = true;
    // 首次摆放 / 页面切换 / 表单开合 / 滚动都会走到这里：补一次整窗重绘，避免覆盖层被
    // 子控件留下的局部无效区裁出「洞」（原因见 request_full_repaint 的注释）。
    request_full_repaint();
  }
}

void set_avoid_rect(float x, float y, float w, float h, bool hide_focused) {
  AvoidRect& a = avoid_rect();
  a.x = x;
  a.y = y;
  a.w = w;
  a.h = h;
  a.hide_focused = hide_focused;
  a.valid = true;
}

void clear_avoid_rect() {
  avoid_rect().valid = false;
  avoid_rect().hide_focused = false;
}

void update_visibility(const UiState& st) {
  // 只负责「立刻隐藏」：显示交给 place() —— 那才知道正确的几何，避免用上一次（或初始
  // 10×10）的旧矩形闪一帧。
  const auto set_visible = [](const char* name, bool visible) {
    auto& map = fields();
    const auto it = map.find(name);
    if (it == map.end() || !it->second) return;
    if (visible) return;
    EditField& e = *it->second;
    if (!e.placed) return;
    ShowWindow(e.hwnd, SW_HIDE);
    e.placed = false;
  };
  // 模态弹层期间隐藏全部输入控件（理由见 place()）。放在最前面：此时没有「该显示哪一个」
  // 的问题，统一收走即可；弹层关闭后的下一帧 place() 会把该显示的重新摆回来。
  if (st.dialog.is_open()) {
    for (const std::string& name : ordered_names()) set_visible(name.c_str(), false);
    return;
  }
  const bool plan_form = (st.page == Page::Plans && st.plan_center.open);
  // 计划中心表单的「数值 / 时刻」是同位置的两个控件，按触发方式二选一（DTP 只能表达钟点，
  // 承载不了「N 分钟后」）。页面在同一位置只画当前生效的那一个，这里负责把另一个收起来 ——
  // 两处必须同时成立，少任一半就会出现「两个控件叠在一起」或「切换后旧控件还留在原地」。
  const bool plan_fixed_time = plan_form && st.plan_center.trigger == 1;
  set_visible("plan_countdown", plan_form && !plan_fixed_time);
  set_visible("plan_time", plan_fixed_time);
  set_visible("plan_label", plan_form);
  // 重复次数只在「定点时刻」下有输入框：倒计时形态本来就只有一次，次数无意义。
  // 每周的星期勾选是自绘的小方块（不是原生控件），因此不在这里登记。
  const bool plan_repeating =
      plan_form && plan_fixed_time && st.plan_center.repeat != wake_repeat::index_of(
                                                        wake_repeat::Repeat::Once);
  set_visible("plan_repeat_count", plan_repeating);
  set_visible("wake_hours", st.page == Page::Wake);
  set_visible("wake_at", st.page == Page::Wake);
  // 重复次数只在「定点唤醒 + 非一次性」时才有意义（一次性没有次数可言，倒计时卡片也不涉及）。
  const bool wake_repeating =
      st.page == Page::Wake &&
      wake_repeat::from_index(st.wake_repeat_sel) != wake_repeat::Repeat::Once;
  set_visible("wake_repeat_count", wake_repeating);
  set_visible("wake_keep_min", st.page == Page::Wake);
  set_visible("remind_lead", st.page == Page::Settings);
  set_visible("poll_interval", st.page == Page::Settings);
  set_visible("push_interval", st.page == Page::Settings);
  // 临时禁用鼠标 / 键盘的时长输入框（卡片在设置页）。
  set_visible("input_lock_min", st.page == Page::Settings);
  // 闲置检测的两个输入框只在显示页可见（卡片在显示页）。
  set_visible("idle_minutes", st.page == Page::Display);
  set_visible("idle_dim_percent", st.page == Page::Display);
  // 定时亮度卡片（3.22.0）：三个输入框只在表单展开时出现；重复次数与计划中心同一语义 ——
  // 一次性没有次数可言，那时那一格留空（自绘的周几方块不是原生控件，不在这里登记）。
  const bool bright_form = st.page == Page::Display && st.bright_schedule.form_open;
  set_visible("bright_plan_time", bright_form);
  set_visible("bright_plan_percent", bright_form);
  set_visible("bright_plan_repeat_count",
              bright_form && st.bright_schedule.repeat !=
                                 wake_repeat::index_of(wake_repeat::Repeat::Once));
  // 性能监控页的四个阈值输入框（卡片在性能页）。
  set_visible("metrics_cpu_max", st.page == Page::Metrics);
  set_visible("metrics_gpu_max", st.page == Page::Metrics);
  set_visible("metrics_fan_max", st.page == Page::Metrics);
  set_visible("metrics_notify_sec", st.page == Page::Metrics);
  // 截图页的两个输入框（3.23.0）：原生 EDIT 不再随 GDI+ 画布换页，“离开时这里不收起”
  // 会让它停在最后一次摆放的坐标上，切回首页仍看得见。
  set_visible("screenshot_save_dir", st.page == Page::Screenshot);
  set_visible("screenshot_block_apps", st.page == Page::Screenshot);
  const bool programs_page = st.page == Page::Programs;
  const auto& programs = st.programs_page;
  const bool programs_form = programs_page && !programs.pipelines_workspace && programs.form_open;
  const bool pipeline_form = programs_page && programs.pipelines_workspace && programs.pipeline_form_open;
  set_visible("program_name", programs_form);
  set_visible("program_executable_path", programs_form);
  set_visible("program_arguments", programs_form);
  set_visible("program_working_directory", programs_form);
  set_visible("program_process_name", programs_form);
  set_visible("program_window_title", programs_form);
  set_visible("program_graceful_timeout", programs_form);
  set_visible("pipeline_name", pipeline_form && !programs.node_form_open);
  set_visible("pipeline_node_value", pipeline_form && programs.node_form_open &&
              automation_pipeline::detail::node_accepts_value(programs.node_draft.kind));
}

void focus_by_index(int index) {
  const auto& names = ordered_names();
  if (index < 0 || index >= static_cast<int>(names.size())) return;
  const auto it = fields().find(names[static_cast<std::size_t>(index)]);
  if (it == fields().end() || !it->second || !it->second->hwnd) return;
  HWND h = it->second->hwnd;
  if (!IsWindowVisible(h)) return;  // 不可见的框（例如规则表单没展开）不抢焦点
  SetFocus(h);
  // 光标放到末尾：用户点是「框内空白」，语义上等价于接着已有内容继续输入；
  // 不显式设置的话光标会停在 0（上次的选择位置），像是「从第一个字开始改」。
  const LRESULT len = SendMessageW(h, WM_GETTEXTLENGTH, 0, 0);
  SendMessageW(h, EM_SETSEL, static_cast<WPARAM>(len), static_cast<LPARAM>(len));
}

void focus_next(bool reverse) {
  const HWND current = GetFocus();
  const auto& names = ordered_names();
  std::vector<int> visible;
  visible.reserve(names.size());
  for (int i = 0; i < static_cast<int>(names.size()); ++i) {
    const auto it = fields().find(names[static_cast<std::size_t>(i)]);
    if (it != fields().end() && it->second && it->second->hwnd &&
        IsWindowVisible(it->second->hwnd)) {
      visible.push_back(i);
    }
  }
  if (visible.empty()) return;
  int current_pos = -1;
  for (int i = 0; i < static_cast<int>(visible.size()); ++i) {
    const auto it = fields().find(
        names[static_cast<std::size_t>(visible[static_cast<std::size_t>(i)])]);
    if (it != fields().end() && it->second && it->second->hwnd == current) {
      current_pos = i;
      break;
    }
  }
  const int step = reverse ? -1 : 1;
  int next = current_pos < 0 ? (reverse ? static_cast<int>(visible.size()) - 1 : 0)
                             : (current_pos + step + static_cast<int>(visible.size())) %
                                   static_cast<int>(visible.size());
  focus_by_index(visible[static_cast<std::size_t>(next)]);
}

HBRUSH ctl_color(HDC dc, HWND child) {
  if (!is_edit_hwnd(child)) return nullptr;
  const Palette& p = current_palette();
  // 底色取卡片色：控件比外框小一圈，底色只有与卡片一致，露出来的自绘圆角描边
  // 才像是这个框的边框（否则会看到一圈白底缺口）。文字色同理跟随主题。
  SetTextColor(dc, RGB(p.text_primary.r, p.text_primary.g, p.text_primary.b));
  SetBkColor(dc, RGB(p.surface_card.r, p.surface_card.g, p.surface_card.b));
  return brush_for_current_theme();
}

void refresh_colors() {
  // 子窗口不随父窗口重绘：主题切换后必须逐个显式重绘，否则会停在旧配色。
  for (auto& kv : fields()) {
    if (kv.second && kv.second->hwnd) InvalidateRect(kv.second->hwnd, nullptr, TRUE);
  }
}

void on_text_changed(HWND child) {
  for (auto& kv : fields()) {
    EditField* e = kv.second.get();
    if (!e || e->hwnd != child) continue;
    if (e->placeholder.empty()) return;  // 没有提示的输入框不必跟踪空态
    const bool empty = (GetWindowTextLengthW(child) == 0);
    if (empty == e->text_empty) return;
    e->text_empty = empty;
    // 空态翻转必须整块重绘：否则首个字符只盖住提示的一部分，剩下的提示像素会留成幽灵文字；
    // 删空最后一个字符时也要让提示重新出现。
    InvalidateRect(child, nullptr, TRUE);
    return;
  }
}

std::optional<std::string> text_of(const char* name) {
  auto& map = fields();
  const auto it = map.find(name);
  if (it == map.end() || !it->second) return std::nullopt;
  // 一律是控件原文；钟点字段由调用方按 "HH:MM" 解释（唯一真源见 src/clock_hm.h）。
  return read_text(it->second->hwnd);
}

void set_text(const char* name, const std::string& value) {
  auto& map = fields();
  const auto it = map.find(name);
  if (it == map.end() || !it->second) return;
  EditField& e = *it->second;
  SetWindowTextW(e.hwnd, to_wide(value).c_str());
  if (e.binding) *e.binding = value;
  // 程序化写值不会发 EN_CHANGE（那是用户编辑才有的通知），空态与提示的显示要自己同步。
  e.text_empty = value.empty();
  InvalidateRect(e.hwnd, nullptr, TRUE);
}

}  // namespace gui::edit_fields
