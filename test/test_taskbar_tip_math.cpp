// 单元测试：悬停占用提示的「系统图标」判据（gui/taskbar_tip_math.h）。
// 该头不 include <windows.h> / GDI+，因此本测试可独立链接运行。
//
// **用例来源**：本机 Win11 任务栏真实抓取的无障碍树（UIA 的 Name / ClassName /
// AutomationId 三元组，抓取脚本见提交说明）。分三类：
//   · 系统按钮（开始 / 搜索 / 通知区 / 时钟 / 输入法 / 显示桌面）；
//   · 通知区托盘图标（含第三方应用：微信 / Twinkle Tray —— 它们是 "Item N"，没有窗口标题）；
//   · 任务栏应用按钮 —— 这一类的断言全是**不许被误滤**：判据一旦写宽，代价正是这个功能的
//     目标（最小化的应用）不再弹提示，而那种失效在界面上完全看不出来。
//
// 另有一组「任务栏表面」用例（3.20.8）：类名相同、属主不同必须分得开 ——
// Windows.UI.Core.CoreWindow 在任务栏与微软应用商店里都叫这个名字，只看类名就会把商店
// 内容当成任务栏，菜单划过它的任意按钮都会弹出占用卡片。
#include <cstdio>
#include <string>

#include "gui/taskbar_tip_math.h"

namespace {

int g_fail = 0;

#define CHECK(cond, name)                                                     \
  do {                                                                        \
    if (cond) {                                                               \
      std::printf("[PASS] %s\n", name);                                       \
    } else {                                                                  \
      std::printf("[FAIL] %s\n", name);                                       \
      ++g_fail;                                                               \
    }                                                                         \
  } while (0)

using gui::taskbar_tip_math::classify;
using gui::taskbar_tip_math::is_notification_area_host_class;
using gui::taskbar_tip_math::is_taskbar_host_class;
using gui::taskbar_tip_math::is_taskbar_surface;
using gui::taskbar_tip_math::primary_token;
using gui::taskbar_tip_math::right_click_latch_released;
using gui::taskbar_tip_math::TargetKind;

const char* kind_label(TargetKind kind) {
  switch (kind) {
    case TargetKind::App: return "App";
    case TargetKind::TrayIcon: return "TrayIcon";
    case TargetKind::SystemIcon: return "SystemIcon";
  }
  return "?";
}

// 三类的判别：不弹（SystemIcon）/ 由托盘开关控制的（TrayIcon）/ 主目标（App）。
void expect_kind(TargetKind want, const wchar_t* name, const wchar_t* class_name,
                 const wchar_t* automation_id, const char* label, bool in_tray_area = false) {
  const TargetKind got = classify(name, class_name, automation_id, in_tray_area);
  if (got == want) {
    std::printf("[PASS] %s\n", label);
    return;
  }
  std::printf("[FAIL] %s（期望 %s，实际 %s）\n", label, kind_label(want), kind_label(got));
  ++g_fail;
}

void expect_system(const wchar_t* name, const wchar_t* class_name, const wchar_t* automation_id,
                   const char* label, bool in_tray_area = false) {
  expect_kind(TargetKind::SystemIcon, name, class_name, automation_id, label, in_tray_area);
}

void expect_app(const wchar_t* name, const wchar_t* class_name, const wchar_t* automation_id,
                const char* label, bool in_tray_area = false) {
  expect_kind(TargetKind::App, name, class_name, automation_id, label, in_tray_area);
}

void expect_tray(const wchar_t* name, const wchar_t* class_name, const wchar_t* automation_id,
                 const char* label, bool in_tray_area = true) {
  expect_kind(TargetKind::TrayIcon, name, class_name, automation_id, label, in_tray_area);
}

// ── 主名切分（判据的地基：切错了下面全是错的）──
void test_primary_token() {
  CHECK(primary_token(L"通知 V 形") == L"通知", "主名：通知 V 形 → 通知");
  CHECK(primary_token(L"扬声器: 静音") == L"扬声器", "主名：扬声器: 静音 → 扬声器");
  CHECK(primary_token(L"操作中心，没有新通知(关闭)") == L"操作中心",
        "主名：操作中心，没有新通知(关闭) → 操作中心");
  CHECK(primary_token(L"显示隐藏的图标") == L"显示隐藏的图标", "主名：无分隔符时整串保留");
  CHECK(primary_token(L"  显示隐藏的图标 ⌄ ") == L"显示隐藏的图标", "主名：首尾装饰与空白先去掉");
  CHECK(primary_token(L"Microsoft Edge") == L"Microsoft", "主名：应用名字照常切（不命中名单即可）");
  CHECK(primary_token(L"") == L"", "主名：空串不崩");
}

// ── 系统按钮：类名 / id 命中（Win11 实测）──
void test_system_by_structure() {
  expect_system(L"开始", L"Start", L"", "系统：开始（class=Start）");
  expect_system(L"搜索", L"TrayButton", L"4103", "系统：搜索（class=TrayButton）");
  expect_system(L"操作中心，没有新通知(关闭)", L"TrayButton", L"",
                "系统：时钟 / 操作中心（class=TrayButton）");
  expect_system(L"输入法模式图标 - 单击右键查看微信输入法设置", L"IMEModeButton", L"",
                "系统：输入法模式图标（class=IMEModeButton）");
  expect_system(L"任务栏输入指示 - 中文(简体，中国)", L"InputIndicatorButton", L"",
                "系统：任务栏输入指示（class=InputIndicatorButton）");
  // 时钟的类名（Win11 实测）：按类认比按名字认稳，不吃语言与名字写法差异。
  expect_system(L"系统时钟, 19:01:12", L"TrayClockWClass", L"", "系统：时钟（class=TrayClockWClass）");
  expect_system(L"显示桌面", L"TrayShowDesktopButtonWClass", L"307",
                "系统：显示桌面（class=TrayShowDesktopButtonWClass）");
}

// ── 通知区里那两类必须分清楚（3.20.6 的核心）──
//
// 第三方托盘图标 → TrayIcon（由独立开关控制）；系统那几个 → SystemIcon（永远不弹）。
// 分错的后果是双向的：把微信当系统图标 → 开关打开也没反应；把网络图标当托盘图标 →
// 用户开了开关就又在箭头/网络图标上看到那张没用的卡片。
void test_tray_vs_system() {
  // 第三方（能看占用才有意义）
  expect_tray(L"微信", L"", L"Item 4", "托盘：微信（id=Item 4）→ TrayIcon");
  expect_tray(L"Twinkle Tray (80%)", L"", L"Item 3", "托盘：Twinkle Tray → TrayIcon");
  expect_tray(L"Clash Verge", L"", L"Item 6", "托盘：Clash Verge → TrayIcon");
  expect_tray(L"hibernate-ctl", L"", L"", "托盘：自家图标（只能靠容器认）→ TrayIcon", true);
  expect_tray(L"任何奇怪的名字", L"", L"", "托盘：名字不认识也归 TrayIcon（容器说了算）", true);
  // 系统（永远不弹）
  expect_system(L"电量充满(100%)", L"", L"", "系统：电池（名字前缀「电量」）");
  expect_system(L"扬声器: 静音", L"", L"Item 1", "系统：音量（名字带状态，仍按名字认）");
  expect_system(L"DSJ\r\nInternet 访问", L"", L"Item 2",
                "系统：网络（名字以 SSID 打头，靠「Internet 访问」认）");
  expect_system(L"DSJ\r\nInternet 访问", L"", L"", "系统：网络（连 id 都没有也要认出来）", true);
  expect_system(L"未连接 - 无 Internet 访问", L"", L"", "系统：网络（断网态文案）", true);
}

// ── 通知区容器：祖先链上有 TrayNotifyWnd / SysPager ──
//
// 这一条回答的是「在不在通知区」，而不是「是不是系统图标」：里面既有系统那几个（靠名字 /
// 类名再判），也有第三方托盘图标。任务栏应用按钮挂在 XAML 岛那个窗口下，容器这条不命中。
void test_tray_area_container() {
  // 反例：同样这些名字出现在**任务栏按钮**上（不在通知区）时必须放行。
  expect_app(L"hibernate-ctl · 电源计划", L"", L"", "应用：自家主窗口按钮（不在通知区，放行）",
             false);
  expect_app(L"微信", L"", L"", "应用：微信窗口按钮（不在通知区且无 Item id，放行）", false);
}

// ── 只按名字认的几种（Win10 / 其它语言里没有那套类名与 id）──
void test_system_by_name() {
  // 电源 / 网络两族的其它文案（3.20.10 补的名单）：有线 / 无线 / 飞行模式 / 节能各占一个
  // 通知区位置，漏掉哪一个那个图标上就会留一张空卡片。
  expect_system(L"以太网", L"", L"", "系统：网络（有线：以太网）");
  expect_system(L"本地连接", L"", L"", "系统：网络（Win7 式「本地连接」）");
  expect_system(L"无线网络连接", L"", L"", "系统：网络（Win7 式「无线网络连接」）");
  expect_system(L"Wi-Fi", L"", L"", "系统：网络（无线：Wi-Fi）");
  expect_system(L"Ethernet", L"", L"", "系统：网络（英文：Ethernet）");
  expect_system(L"飞行模式", L"", L"", "系统：飞行模式");
  expect_system(L"Airplane mode", L"", L"", "系统：飞行模式（英文）");
  expect_system(L"节能", L"", L"", "系统：电池节能模式");
  expect_system(L"电源和电池", L"", L"", "系统：电源（「电源和电池」）");
  expect_system(L"显示隐藏的图标", L"", L"", "系统：溢出区箭头（只按名字认）");
  expect_system(L"显示隐藏的图标 ⌄", L"", L"", "系统：溢出区箭头（名字带装饰）");
  expect_system(L"Show hidden icons", L"", L"", "系统：Show hidden icons");
  expect_system(L"任务视图", L"", L"", "系统：任务视图");
  expect_system(L"14:38", L"", L"", "系统：时钟（纯时间文本，在通知区）", true);
  expect_system(L"2026/10/16 14:38", L"", L"", "系统：时钟（日期 + 时间）", true);
  expect_system(L"时钟", L"", L"", "系统：时钟（文案形式）", true);
  // Win11 实测名字：主名是「系统时钟」而不是「时钟」，且前面带汉字 —— 3.20.6 曾因此把它
  // 当成第三方托盘图标，托盘开关一开就弹出「未采集到该程序的占用」（用户报的截图）。
  expect_system(L"系统时钟, 18:41:12", L"", L"", "系统：时钟（实测名「系统时钟, 18:41:12」）", true);
  expect_system(L"系统时钟", L"", L"", "系统：时钟（只有主名）", true);
  expect_system(L"System clock, 18:41", L"", L"", "系统：时钟（英文名）", true);
  expect_system(L"2026年10月16日 星期五", L"", L"", "系统：时钟（中文日期形态）", true);
  // 反向：这些名字出现在**任务栏按钮**上（不在通知区）时必须放行 —— 定时器 / 录屏 /
  // 截图工具的窗口标题里出现日期或「时钟」二字很常见，误判会让用户看不到卡片。
  expect_app(L"时钟 - 计时器", L"", L"", "应用：Windows 时钟应用（名字里有「时钟」但不在通知区）");
  expect_app(L"2026/10/16 会议记录", L"", L"", "应用：标题带日期（不在通知区）");
  expect_app(L"Screen 2026年10月16日 18:41", L"", L"", "应用：截图工具式标题（不在通知区）");
}

// ── 应用按钮：一条都不许被滤掉 ──
void test_apps_are_kept() {
  expect_app(L"Directory Opus", L"", L"", "应用：Directory Opus");
  expect_app(L"GitHub Desktop", L"", L"", "应用：GitHub Desktop");
  expect_app(L"Microsoft Edge", L"", L"", "应用：Microsoft Edge");
  expect_app(L"苏州机构运营平台 - Google Chrome - 1 个运行窗口", L"", L"",
             "应用：Chrome（标题很长，主名是应用名）");
  expect_app(L"detail.vue - data_resource_center_ui - Visual Studio Code - 2 个运行窗口", L"",
             L"", "应用：VS Code");
  expect_app(L"记事本 - 未命名", L"", L"", "应用：记事本（中文标题）");
  // 同一个名字在托盘里是系统图标（id=Item N），在任务栏按钮上就是应用 —— 两个信号各管一边。
  expect_app(L"微信", L"", L"", "应用：微信窗口按钮（没有 Item id，放行）");
  // 英文单词开头的窗口标题不能被误伤（英文条目要求整名相等）。
  expect_app(L"Wi-Fi Analyzer", L"", L"", "应用：Wi-Fi Analyzer（英文网络条目按整名匹配）");
  expect_app(L"Ethernet controller tool", L"", L"", "应用：Ethernet controller tool（整名不等）");
  expect_app(L"Start menu settings", L"", L"", "应用：Start menu settings（英文条目不按主名匹配）");
  expect_app(L"Search results", L"", L"", "应用：Search results");
  expect_app(L"Network monitor", L"", L"", "应用：Network monitor");
  // 时钟判据只认「数字 + 时间日期分隔符」，含汉字 / 字母的窗口标题一律放行。
  expect_app(L"2026/10/16 报表", L"", L"", "应用：2026/10/16 报表（含汉字，不是时钟）");
  expect_app(L"123456", L"", L"", "应用：纯数字标题（没有时间分隔符，不是时钟）");
  expect_app(L"", L"", L"", "空名字：不判成系统图标（交给上层如实写「未采集到」）");
}

// ── 任务栏表面：类名 **与** 属主（3.20.8）──
//
// 这条闸拦的是「把应用内容当成任务栏」：`Windows.UI.Core.CoreWindow` 是所有 UWP 应用的
// 内容窗口类名，微软应用商店里遍地都是 —— 只看类名，光标划过商店里的任意按钮都会弹出
// 占用卡片（用户报的正是这条）。同一个类名，属主是 shell 才是任务栏。
void test_taskbar_surface() {
  // 白名单本身
  CHECK(is_taskbar_host_class(L"Shell_TrayWnd"), "表面：类名 Shell_TrayWnd 在白名单");
  CHECK(is_taskbar_host_class(L"shell_traywnd"), "表面：类名比对不吃大小写");
  CHECK(is_taskbar_host_class(L"NotifyIconOverflowWindow"), "表面：类名溢出面板在白名单");
  CHECK(is_taskbar_host_class(L"Windows.UI.Core.CoreWindow"), "表面：类名 CoreWindow 在白名单");
  CHECK(!is_taskbar_host_class(L"ApplicationFrameWindow"), "表面：UWP 应用顶层窗口类名不在白名单");
  CHECK(!is_taskbar_host_class(L"Chrome_WidgetWin_1"), "表面：普通应用窗口类名不在白名单");
  CHECK(!is_taskbar_host_class(L""), "表面：空类名不算");

  // 两个信号的组合：任务栏（shell 的窗口）放行，应用内容（别的进程）一律拦下
  CHECK(is_taskbar_surface(L"Shell_TrayWnd", true), "表面：任务栏（属主 explorer）→ 是");
  CHECK(is_taskbar_surface(L"Windows.UI.Core.CoreWindow", true),
        "表面：任务栏内容窗口（属主 explorer）→ 是");
  CHECK(is_taskbar_surface(L"XamlExplorerHostIslandWindow", true),
        "表面：任务栏 XAML 宿主（属主 explorer）→ 是");
  CHECK(!is_taskbar_surface(L"Windows.UI.Core.CoreWindow", false),
        "表面：微软应用商店的内容窗口（属主不是 explorer）→ 不是");
  CHECK(!is_taskbar_surface(L"XamlExplorerHostIslandWindow", false),
        "表面：第三方 XAML 岛（属主不是 explorer）→ 不是");
  // 类名不在白名单时，属主是不是 shell 都不算（shell 的其它窗口不代表任务栏）
  CHECK(!is_taskbar_surface(L"ApplicationFrameWindow", true),
        "表面：类名不在白名单（哪怕属主是 explorer）→ 不是");
}

// ── 电源 / 电池的状态串（3.20.11）──
//
// Windows 的电池图标不叫「电池」，名字是状态串：「95% 可用(已接通电源)」/「Battery: 95%」。
// 主名按分隔符一切就是「95%」，名单里那些「电源 / 电池 / 电量」的字样一个都不在，于是弹出
// 一张「未采集到该程序的占用」（用户截图里的第一张卡片）。
void test_battery_status() {
  expect_system(L"95% 可用(已接通电源)", L"", L"", "电源：95% 可用(已接通电源)");
  expect_system(L"100％ 可用", L"", L"", "电源：全角百分号打头");
  expect_system(L"已接通电源", L"", L"", "电源：没有百分比的文案");
  expect_system(L"还剩 2 小时 15 分(95%)", L"", L"", "电源：剩余时间口径");
  expect_system(L"95% available (plugged in)", L"", L"", "电源：英文 plugged in");
  expect_system(L"Battery: 95%", L"", L"", "电源：英文 Battery: 95%");
  // 反向：这两条不许被当成系统图标 —— 判据写宽就会让真应用看不到卡片。
  expect_app(L"内存 95% 可用", L"", L"", "应用：标题里含百分比但不是电源形状");
  expect_app(L"Battery Mode", L"", L"", "应用：Battery Mode（第三方电池工具，照弹）");
}

// ── 网络：分类必须看**全文**（3.20.11）──
//
// 名字是「<SSID>\r\nInternet 访问」：卡片标题取第一行（SSID），分类必须用原文，
// 否则「Internet 访问」这半句在分类之前就丢了，卡片顶着一张 SSID 弹出来（用户第二张截图）。
void test_network_tooltip() {
  expect_system(L"DSJ\r\nInternet 访问", L"", L"", "网络：原文带 Internet 访问 → 系统图标");
  expect_system(L"DSJ\nInternet access", L"", L"", "网络：英文原文 → 系统图标");
  expect_app(L"DSJ", L"", L"", "应用：只剩第一行（SSID）时不认成网络图标");
}

// ── 通知区宿主窗口（3.20.10）──
//
// Win10 的网络 / 音量 / 电源不是 UIA 的 Button（是 ToolbarWindow32 的 item），命中不到
// 按钮时若沿用上一拍，卡片就赖在通知区不走。判据因此落在**宿主窗口**上：
// 这些类名出现即视为「系统图标区」，清掉残留卡片。
void test_notification_area_host() {
  CHECK(is_notification_area_host_class(L"TrayNotifyWnd"), "通知区：TrayNotifyWnd");
  CHECK(is_notification_area_host_class(L"SysPager"), "通知区：SysPager");
  CHECK(is_notification_area_host_class(L"TrayInputIndicatorWClass"), "通知区：输入法指示条");
  CHECK(is_notification_area_host_class(L"TrayClockWClass"), "通知区：时钟");
  CHECK(is_notification_area_host_class(L"TrayButton"), "通知区：操作中心按钮");
  CHECK(is_notification_area_host_class(L"trayclockwclass"), "通知区：类名比对不吃大小写");
  // 下面几条是「不许误判」：
  CHECK(!is_notification_area_host_class(L"ToolbarWindow32"),
        "通知区：工具栏本身不算（溢出面板里也有它，算了会把第三方托盘图标一起滤掉）");
  CHECK(!is_notification_area_host_class(L"NotifyIconOverflowWindow"),
        "通知区：溢出面板是独立窗口（3.20.6 的第三方托盘图标照弹）");
  CHECK(!is_notification_area_host_class(L"Shell_TrayWnd"), "通知区：任务栏本身不算");
  CHECK(!is_notification_area_host_class(L""), "通知区：空类名不算");
}

// ── 右击闩（3.20.9）──
//
// 卡片贴在按钮正上方且是 TOPMOST，而右键菜单（跳转列表）就画在同一块区域 —— 解闩早了
// 卡片立刻弹回来压住菜单，用户点不到条目。这里钉的是「按住右键期间绝不解除」这条：
// 拖动、长按右键时菜单还在，只要松手 + 离开右击点才算离开。
void test_right_click_latch() {
  CHECK(!right_click_latch_released(false, 0, 24), "右击闩：没动过（还在原按钮上）→ 不解除");
  CHECK(!right_click_latch_released(false, 10, 24), "右击闩：挪了 10px（没出按钮）→ 不解除");
  CHECK(right_click_latch_released(false, 24, 24), "右击闩：正好达到解除距离 → 解除（含等号）");
  CHECK(right_click_latch_released(false, 40, 24), "右击闩：松开后离开 40px → 解除");
  CHECK(!right_click_latch_released(true, 40, 24), "右击闩：按住右键拖动 40px → 不解除");
  CHECK(!right_click_latch_released(true, 999, 24), "右击闩：按住右键跑很远 → 不解除");
}

}  // namespace

int main() {
  std::printf("== taskbar_tip_math：悬停占用提示的系统图标判据 ==\n");
  test_primary_token();
  test_system_by_structure();
  test_tray_vs_system();
  test_tray_area_container();
  test_system_by_name();
  test_apps_are_kept();
  test_taskbar_surface();
  test_battery_status();
  test_network_tooltip();
  test_notification_area_host();
  test_right_click_latch();
  if (g_fail == 0) {
    std::printf("全部通过\n");
    return 0;
  }
  std::printf("失败 %d 项\n", g_fail);
  return 1;
}
