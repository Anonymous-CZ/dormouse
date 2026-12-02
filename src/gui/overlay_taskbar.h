// 贴底占用悬浮条（todo 第 8 条，HC 3.20.0）。
//
// 需求原文是「鼠标悬浮到桌面最小化的图标上，除了软件名还要显示 CPU/内存/GPU 占用」。
// 但 Windows **没有**任何官方接口能改任务栏图标的原生 tooltip：
//   · 想子类化 tooltips_class32？跨进程 SetWindowLongPtr(GWLP_WNDPROC) 只对同进程窗口有效，
//     唯一办法是往 explorer.exe 注入 DLL —— 会踩 Win11 的缓解措施、被杀软误报，
//     而且 explorer 崩溃 = 用户桌面直接没了。已明确排除。
//   · 官方唯一能加东西的是 ITaskbarList3::ThumbBarAddButtons（缩略图下方最多 3 个按钮），
//     位置与形态都不是 tooltip，还占任务栏空间。
// 因此改为自绘一条贴底悬浮条：不碰 explorer、不改原生任务栏，信息量反而更大
//（原生 tooltip 只有名称和图标）。
//
// 两种形态：
//   · 常态：贴底的窄把手，鼠标移入才展开 —— 常驻一个占满底部的面板会挡住用户的桌面；
//   · 展开：一列应用（图标 + 名称 + CPU/内存/GPU 三列读数），右键两次可结束该进程。
//
// 数据来源是 metrics_host 的采样快照，**不额外采集**：悬浮条与性能页看的是同一份数据，
// 两处各采一份必然出现「页面上 13%、悬浮条上 8%」这种自相矛盾。
#pragma once

namespace gui {
namespace overlay_taskbar {

// 开关（config.toml 的 overlayEnabled，3.20.2 起缺键默认关）。
// 关闭时窗口立即隐藏并销毁，不留常驻顶层窗口。
void set_enabled(bool enabled);
bool enabled();

// 主心跳每拍调用：按需建窗/显示/隐藏，并在采样有新数据时重绘。
// 之所以由心跳驱动而不是自建定时器：数据本来就是一秒一拍的，
// 多一个定时器只会多一份「什么时候该重绘」的判断。
void tick();

// 退出清理（必须早于 GDI+/COM 反初始化，与 osd::teardown 同一时序）。
void teardown();

// **仅调试路径使用**：强制展开形态并显示。
//
// 为什么需要它：展开的触发条件是「鼠标移进来」，而这在离屏截图 / 自动化里做不到 ——
// 没有这条开关，展开形态（行布局、数值对齐、右键命中区）**永远不会被验收过**，
// 「截图看着没问题」就成了假的。与 --debug-thermal / --debug-kill 同一类做法。
void set_debug_expanded(bool expanded);

// 悬浮条是否处于展开形态（供调试与状态展示）。
bool expanded();

}  // namespace overlay_taskbar
}  // namespace gui
