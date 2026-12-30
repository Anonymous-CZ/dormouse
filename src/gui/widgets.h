// 自绘控件库（GDI+，双缓冲由调用方提供 Graphics）。
// 风格对齐 Rust widgets.rs：卡片圆角 8 / 控件圆角 4 / 控件高 32。
#pragma once

#include <string>
#include <vector>

#include "gui/theme.h"

namespace gui {

struct RectF {
  float x = 0, y = 0, w = 0, h = 0;
  RectF() = default;
  RectF(float xx, float yy, float ww, float hh) : x(xx), y(yy), w(ww), h(hh) {}
  bool contains(float px, float py) const {
    return px >= x && px < x + w && py >= y && py < y + h;
  }
};

// 前置声明（避免在头里拉 gdiplus）
namespace gdi {
struct GraphicsDeleter;
}

// 按钮样式。
enum class BtnStyle { Accent, Standard, Subtle, Danger };
// 控件状态。
enum class BtnState { Normal, Hover, Press, Disabled };

struct Button {
  std::string text;
  const char* icon = nullptr;  // gui::icons::XXX path；空则无图标
  BtnStyle style = BtnStyle::Standard;
  bool enabled = true;
  RectF rect;
  // 悬浮提示文案（空 = 该按钮无提示）。由 draw_command_button 透传进命中表，
  // 鼠标停住约半秒后由 overlays::draw_tooltip 弹出（见 kTooltipDelayMs）。
  // 刻意放在结构体末尾：现有 5 元素聚合初始化（Button{text, icon, style, enabled, rect}）
  // 全部保持有效，不需要批量改写调用点。
  std::string tooltip;

  // 图标视觉尺寸（逻辑像素，默认 16）。个别按钮需要让图标不超过旁边文字时单独调小。
  float icon_size = 16.0f;

  // 点击测试。
  bool hit(float px, float py) const { return enabled && rect.contains(px, py); }
};

struct Chip {
  std::string text;
  Tone tone = Tone::Neutral;
  bool dot = false;  // 前置圆点
};

// 开关（布尔项）。
// 几何与设置页原先内联画出来的开关逐参数一致（轨道 40×20 圆角 10，圆点 16×16 内缩 2px），
// 抽成控件只为「开关画法只有一份」——否则软件控制页复制一份后，改样式必然出现两处漂移。
// 命中区由调用方决定：设置页用整行，软件控制页用「开关 + 说明文字」整块。
constexpr float kSwitchTrackW = 40.0f;
constexpr float kSwitchTrackH = 20.0f;

struct Switch {
  bool on = false;
  bool enabled = true;
  RectF rect;  // 轨道矩形（调用方按 40×20 摆放）
};

struct InfoBar {
  std::string title;
  std::string desc;
  Tone tone = Tone::Neutral;
  bool closable = false;
  RectF rect;
  RectF close_rect;  // 关闭按钮热区（closable 时有效）
  // 关闭按钮悬停态（页面把 hover_id 命中到关闭命令时置 true）。刻意放在最后：既有
  // `{title, desc, tone, closable, rect, close_rect}` 聚合初始化全部保持有效。
  bool close_hover = false;
};

struct Segmented {
  std::vector<std::string> items;
  int selected = 0;
  // 悬停格下标（-1 = 无）。分段选择「一格一个命令」，命中表里没有它的 BtnState，
  // 因此由页面把 hover_id 换算成下标传进来；不传时与从前完全一致（无悬停反馈）。
  int hover = -1;
  // 标签页样式：不画整块轨道和边框，只在选中格底部画主色指示条。
  bool underline = false;
  RectF rect;
};

// 滑块的视觉尺寸（逻辑单位）：轨道细、手柄大。
// 页面的命中热区刻意取「整行」而不是这 8px 细轨 —— 细轨既难点中，也不好按住拖动。
// 轨道几何（左右内缩半个手柄）统一由 slider_math::track_geometry 换算，
// 页面把换算结果存进 UiState，供 window.cpp 的拖拽换算复用（同一套数学，不会错位）。
constexpr float kSliderTrackH = 8.0f;
constexpr float kSliderHandleSize = 20.0f;

// 连续值滑块（0~100 之类）。
// 交互（按下跳值 / 拖动 / 松手提交）由 window.cpp 负责，本控件只负责画。
struct Slider {
  float value = 0;
  float min = 0;
  float max = 100;
  bool enabled = true;
  bool dragging = false;  // 拖动中：手柄加深加粗，给出「正在拖」的反馈
  RectF rect;             // 整行矩形（含手柄左右各半个的留白）
};

// ── 三频段实时幅度条（声音锁）──
//
// 三条**平行**（各自独立）的窄进度条，分别对应低频 / 中频 / 高频：每条自左向右实时填充，
// 填充色随该条幅度在「浅绿 → 浅黄 → 浅红」之间插值（插值位置由 sound_lock_math::color_stop
// 给出 —— 那是纯逻辑且已单测，绘制层不重复写一遍分段判断）。
// 每条上叠一条全高的门限红线：**各条按自己的 0~100% 尺度**定位，因此三条红线是「同一比例、
// 不同像素位置」，换算统一走 sound_lock_math::limit_line_x（绘制与拖拽同源）。
//
// 绘制与命中同源：调用方把同一份几何交给本控件与 FrameContext::register_hit。
constexpr int kBandMeterCount = 3;       // 必须等于 sound_lock_math::kBandCount

struct BandMeter {
  RectF bars[kBandMeterCount];                         // 三条各自的轨迹矩形
  float values[kBandMeterCount] = {0.0f, 0.0f, 0.0f};  // 每条幅度 0~100
  int limit_percent = 80;  // 门限（红线位置，按各条自己的尺度）
  bool enabled = true;     // false = 无法采集：条与红线都画成禁用色
  bool dragging = false;   // 门限正在拖动（线条加粗）
};

// ───────────────────────── 绘制函数 ─────────────────────────
// 均接收 GDI+ Graphics 指针（void* 避免 include gdiplus 头扩散）。

// 三频段幅度条 + 门限红线。
void draw_band_meter(void* gfx, const BandMeter& meter);

// 圆角卡片底。
// hover=true 时在卡片底色上叠一层 control_hover（半透明，亮/暗主题各一套）：「整张卡片可点」
// 的容器（软件控制页的软件行）靠它表达可点性 —— 没有这一层，点整行会选中该软件，但鼠标
// 划过去毫无反应，用户只能靠试。叠加发生在内容之前，所以调用方照旧「先 draw_card 再画内容」。
void draw_card(void* gfx, const RectF& r, float radius = 8.0f, bool hover = false);

// 按钮（四样式 × hover/press/disabled 四态）。
void draw_button(void* gfx, const Button& btn, BtnState state);

// 状态徽章（高度 22，圆角 11）。
void draw_chip(void* gfx, const RectF& r, const Chip& chip);

// InfoBar（左 3px 语义竖条 + 标题/描述 + 可选关闭）。
void draw_info_bar(void* gfx, const InfoBar& bar);

// 分段选择器。
void draw_segmented(void* gfx, const Segmented& seg);

// 滑块（圆角轨道 + accent 已填充段 + 圆形手柄，四态：normal/hover/press/disabled）。
void draw_slider(void* gfx, const Slider& slider, BtnState state);

// 开关（圆角轨道 + 白色圆点，四态：normal/hover/press/disabled）。
// 开 = accent 底 + 圆点靠右，关 = control_alt 底 + 圆点靠左；hover/press 只提亮轨道。
void draw_switch(void* gfx, const Switch& sw, BtnState state);

// 文本。font: 0=正文13 1=次级12 2=标题16 3=大标题20 4=等宽倒计时 5=小号11
//            6=等宽14 7=小号加粗11（与 5 同字号，只多一个字重）
// 返回文本宽度。
float draw_text(void* gfx, const std::string& text, float x, float y, int font,
                const Color& color, bool vcenter_in = false, float line_h = 0);

// 测量文本宽度（同 font 编号）。
float measure_text(const std::string& text, int font);

// 释放字体缓存（必须在 GdiplusShutdown 之前调用：字体是 GDI+ 对象，若留到 CRT
// 退出阶段才析构，那时 GDI+ 已关闭，会访问冲突导致进程以 0xC0000005 结束）。
void reset_font_cache();

// 单行文本截断到指定宽度（尾部加 "…"）。
std::string ellipsize(const std::string& text, int font, float max_w);

// 多行文本按宽度折行（UTF-8 安全：切点必然落在字符边界上；先按 '\n' 分段再逐段折行）。
// 与 ellipsize 的分工：**单行**截断用 ellipsize；要完整读完一段长文案（更新说明、版本历史）
// 用这个。两处各写一份折行/截断算法迟早在 UTF-8 边界或换行处理上漂移，
// 因此这里是全工程唯一实现（3.14.2 从 overlays.cpp 的 wrap_lines 提上来）。
std::vector<std::string> wrap_text(const std::string& text, int font, float max_w,
                                   std::size_t max_lines);

// 图标绘制：center + size（正方形）。图标为 Lucide 24×24 viewBox 矢量路径，
// stroke 是 24×24 viewBox 下的描边宽度（默认 2，Lucide 标准）。
void draw_icon(void* gfx, const char* path_d, float cx, float cy, float size,
               const Color& color, float stroke = 2.0f);

// 圆角矩形描边。
void draw_rounded_stroke(void* gfx, const RectF& r, const Color& c, float radius,
                         float width = 1.0f);

// 圆角矩形填充（小尺寸安全版）。
// 与 draw_card / draw_chip 内部使用的填充逻辑一致，额外增加降级分支：
// 当圆角直径超过矩形宽或高时（细长条、滚动条、选中指示条等）改用实心矩形，
// 避免圆弧互相重叠导致的路径畸变。
void fill_rounded_safe(void* gfx, const RectF& r, const Color& fill, float radius);

// 实心矩形填充（侧栏底、遮罩等大块纯色区域）。
void fill_rect(void* gfx, const RectF& r, const Color& fill);

// 分隔线。
void draw_hline(void* gfx, float x1, float x2, float y, const Color& c);

// 折线（数据页「近期活动」图表用）。
//
// 为什么要单独一条而不是让页面自己 include gdiplus：页面层一律只经 widgets 画图
// （widgets.cpp 是唯一碰 Gdiplus::Pen / Graphics 的地方），页面直接拿 Graphics* 会让
// 「线条吸附物理像素」这类统一处理漏掉一处 —— 150% / 250% 缩放下 1px 线会糊成半透明。
struct PolyPoint {
  float x = 0.0f;
  float y = 0.0f;
};

// 按给定点顺序连线。点数 < 2 时什么都不画（单点由调用方画圆点表达）。
void draw_polyline(void* gfx, const std::vector<PolyPoint>& pts, const Color& c, float width = 2.0f);

// 实心圆点（图表节点 / 图例）。r 为半径。
void draw_dot(void* gfx, float cx, float cy, float r, const Color& c);

// 中文友好截断：UTF-8 按字符（非字节）计数。
size_t utf8_len(const std::string& s);

}  // namespace gui
