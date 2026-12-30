// 软件界面图标：开源图标库 Lucide 的矢量路径（lucide-static 1.94.0）。
//
// 数据来源：lucide-static 1.94.0（https://lucide.dev，ISC；部分源自 Feather 的图标为 MIT）。
// 每个常量是 24×24 viewBox 下的 SVG path 数据，按 Lucide 默认样式描边：
// stroke-width=2、stroke-linecap=round、stroke-linejoin=round、fill=none。
// 许可全文见 third_party/lucide/LICENSE 与 THIRD_PARTY_NOTICES.md。
//
// C++17 inline constexpr：跨 TU 可当常量表达式用（gui/icons.cpp 的别名靠它在静态初始化
// 阶段拿到指针 —— 不能是指向外部变量的动态初始化，否则 page_nav 的静态表会先拿到空串）。
#pragma once

namespace gui::lucide_icons {


inline constexpr const char* MOVE =
    "M12 2v20 "
    "M0 0 m15 19-3 3-3-3 "
    "M0 0 m19 9 3 3-3 3 "
    "M2 12h20 "
    "M0 0 m5 9-3 3 3 3 "
    "M0 0 m9 5 3-3 3 3";

inline constexpr const char* SQUARE =
    "M5 3h14a2 2 0 0 1 2 2v14a2 2 0 0 1 -2 2h-14a2 2 0 0 1 -2 -2v-14a2 2 0 0 1 2 -2z";

inline constexpr const char* CIRCLE =
    "M2 12a10 10 0 1 0 20 0a10 10 0 1 0 -20 0z";

inline constexpr const char* SLASH = "M22 2 2 22";

inline constexpr const char* ARROW_UP_RIGHT =
    "M7 7h10v10 "
    "M7 17 17 7";

inline constexpr const char* PENCIL =
    "M21.174 6.812a1 1 0 0 0-3.986-3.987L3.842 16.174a2 2 0 0 0-.5.83"
    "l-1.321 4.352a.5.5 0 0 0 .623.622l4.353-1.32a2 2 0 0 0 .83-.497z "
    "M0 0 m15 5 4 4";

inline constexpr const char* HIGHLIGHTER =
    "M0 0 m9 11-6 6v3h9l3-3 "
    "M0 0 m22 12-4.6 4.6a2 2 0 0 1-2.8 0l-5.2-5.2a2 2 0 0 1 0-2.8L14 4";

inline constexpr const char* GRID_3X3 =
    "M5 3h14a2 2 0 0 1 2 2v14a2 2 0 0 1 -2 2h-14a2 2 0 0 1 -2 -2v-14a2 2 0 0 1 2 -2z "
    "M3 9h18 "
    "M3 15h18 "
    "M9 3v18 "
    "M15 3v18";

// app-window：外框窗口 + 左侧两个竖条 + 顶部标题栏横线（软件页导航用）。
inline constexpr const char* APP_WINDOW =
    "M4 4h16a2 2 0 0 1 2 2v12a2 2 0 0 1 -2 2h-16a2 2 0 0 1 -2 -2v-12a2 2 0 0 1 2 -2z "
    "M6 4v4 "
    "M10 4v4 "
    "M2 8h20";

inline constexpr const char* TYPE =
    "M12 4v16 "
    "M4 7V5a1 1 0 0 1 1-1h14a1 1 0 0 1 1 1v2 "
    "M9 20h6";

inline constexpr const char* CIRCLE_DOT =
    "M11 12a1 1 0 1 0 2 0a1 1 0 1 0 -2 0z "
    "M2 12a10 10 0 1 0 20 0a10 10 0 1 0 -20 0z";

inline constexpr const char* ZOOM_IN =
    "M3 11a8 8 0 1 0 16 0a8 8 0 1 0 -16 0z "
    "M21 21L16.65 16.65 "
    "M11 8L11 14 "
    "M8 11L14 11";

inline constexpr const char* UNDO_2 =
    "M9 14 4 9l5-5 "
    "M4 9h10.5a5.5 5.5 0 0 1 5.5 5.5 5.5 5.5 0 0 1-5.5 5.5H11";

inline constexpr const char* REDO_2 =
    "m15 14 5-5-5-5 "
    "M20 9H9.5A5.5 5.5 0 0 0 4 14.5 5.5 5.5 0 0 0 9.5 20H13";

inline constexpr const char* COPY =
    "M10 8h10a2 2 0 0 1 2 2v10a2 2 0 0 1 -2 2h-10a2 2 0 0 1 -2 -2v-10a2 2 0 0 1 2 -2z "
    "M4 16c-1.1 0-2-.9-2-2V4c0-1.1.9-2 2-2h10c1.1 0 2 .9 2 2";

inline constexpr const char* SAVE =
    "M15.2 3a2 2 0 0 1 1.4.6l3.8 3.8a2 2 0 0 1 .6 1.4V19a2 2 0 0 1-2 2H5a2 2 0 0 1-2-2V5"
    "a2 2 0 0 1 2-2z "
    "M17 21v-7a1 1 0 0 0-1-1H8a1 1 0 0 0-1 1v7 "
    "M7 3v4a1 1 0 0 0 1 1h7";

inline constexpr const char* PIN =
    "M12 17v5 "
    "M9 10.76a2 2 0 0 1-1.11 1.79l-1.78.9A2 2 0 0 0 5 15.24V16a1 1 0 0 0 1 1h12a1 1 0 0 0 "
    "1-1v-.76a2 2 0 0 0-1.11-1.79l-1.78-.9A2 2 0 0 1 15 10.76V7a1 1 0 0 1 1-1 2 2 0 0 0 "
    "0-4H8a2 2 0 0 0 0 4 1 1 0 0 1 1 1z";

inline constexpr const char* X =
    "M18 6 6 18 "
    "M0 0 m6 6 12 12";

inline constexpr const char* TRASH_2 =
    "M10 11v6 "
    "M14 11v6 "
    "M19 6v14a2 2 0 0 1-2 2H7a2 2 0 0 1-2-2V6 "
    "M3 6h18 "
    "M8 6V4a2 2 0 0 1 2-2h4a2 2 0 0 1 2 2v2";

// ── 主窗口 / 页面 / 浮层（3.36.x）─────────────────────────────────────────
// 与截图工具条同一来源（lucide-static 1.94.0）。多子路径的图标按 SVG 语义保留
// 每个原 <path> 的起点：小写 m 起头的子路径前补 M0 0 复位（原文件各自是独立
// <path>，拼成一个 d 后否则会从上一个子路径的终点算起）。
inline constexpr const char* HOUSE =
    "M15 21v-8a1 1 0 0 0-1-1h-4a1 1 0 0 0-1 1v8 M3 10a2 2 0 0 1 .709-1.528l7-6a2 2 0 0 1 2.582 0l7 6A2 2 "
    "0 0 1 21 10v9a2 2 0 0 1-2 2H5a2 2 0 0 1-2-2z";

inline constexpr const char* FOLDER =
    "M20 20a2 2 0 0 0 2-2V8a2 2 0 0 0-2-2h-7.9a2 2 0 0 1-1.69-.9L9.6 3.9A2 2 0 0 0 7.93 3H4a2 2 0 0 0-2 "
    "2v13a2 2 0 0 0 2 2Z";

inline constexpr const char* ALARM_CLOCK =
    "M4 13a8 8 0 1 0 16 0a8 8 0 1 0 -16 0z M12 9v4l2 2 M5 3 2 6 M0 0 m22 6-3-3 M6.38 18.7 4 21 M17.64 "
    "18.67 20 21";

inline constexpr const char* POWER =
    "M12 2v10 M18.4 6.6a9 9 0 1 1-12.77.04";

inline constexpr const char* MOON =
    "M20.985 12.486a9 9 0 1 1-9.473-9.472c.405-.022.617.46.402.803a6 6 0 0 0 8.268 "
    "8.268c.344-.215.825-.004.803.401";

inline constexpr const char* SUN =
    "M8 12a4 4 0 1 0 8 0a4 4 0 1 0 -8 0z M12 2v2 M12 20v2 M0 0 m4.93 4.93 1.41 1.41 M0 0 m17.66 17.66 "
    "1.41 1.41 M2 12h2 M20 12h2 M0 0 m6.34 17.66-1.41 1.41 M0 0 m19.07 4.93-1.41 1.41";

// 显示器 + 齿轮（Lucide monitor-cog，屏幕页导航）。circle(18,6,3) 转成 path。
inline constexpr const char* MONITOR_COG =
    "M12 17v4 "
    "M0 0 m14.305 7.53.923-.382 "
    "M0 0 m15.228 4.852-.923-.383 "
    "M0 0 m16.852 3.228-.383-.924 "
    "M0 0 m16.852 8.772-.383.923 "
    "M0 0 m19.148 3.228.383-.924 "
    "M0 0 m19.53 9.696-.382-.924 "
    "M0 0 m20.772 4.852.924-.383 "
    "M0 0 m20.772 7.148.924.383 "
    "M22 13v2a2 2 0 0 1-2 2H4a2 2 0 0 1-2-2V5a2 2 0 0 1 2-2h7 "
    "M8 21h8 "
    "M15 6a3 3 0 1 0 6 0a3 3 0 1 0 -6 0z";


// 暗一点的太阳（Lucide sun-dim，屏幕亮度行）。circle(12,12,4) 转成 path。
inline constexpr const char* SUN_DIM =
    "M8 12a4 4 0 1 0 8 0a4 4 0 1 0 -8 0z "
    "M12 4h.01 M20 12h.01 M12 20h.01 M4 12h.01 "
    "M17.657 6.343h.01 M17.657 17.657h.01 M6.343 17.657h.01 M6.343 6.343h.01";

// 日出（Lucide sunrise，定时亮度）。
inline constexpr const char* SUNRISE =
    "M12 3v6 "
    "M16 17a4 4 0 0 0-8 0 "
    "M0 0 m19.07 9.93-1.41 1.41 "
    "M2 17h2 "
    "M20 17h2 "
    "M22 21H2 "
    "M0 0 m4.93 9.93 1.41 1.41 "
    "M0 0 m9 6 3-3 3 3";


// 日落（Lucide sunset，息屏）。
inline constexpr const char* SUNSET =
    "M12 9V3 "
    "M0 0 m15 6-3 3-3-3 "
    "M16 17a4 4 0 0 0-8 0 "
    "M0 0 m19.07 9.93-1.41 1.41 "
    "M2 17h2 "
    "M20 17h2 "
    "M22 21H2 "
    "M0 0 m4.93 9.93 1.41 1.41";


inline constexpr const char* PLUS =
    "M5 12h14 M12 5v14";

inline constexpr const char* CHECK =
    "M20 6 9 17l-5-5";

// 裁切（Lucide crop）：两个 L 形直角，交汇处截出矩形。
inline constexpr const char* CROP =
    "M6 2v14a2 2 0 0 0 2 2h14 M18 22V8a2 2 0 0 0-2-2H2";

inline constexpr const char* INFO =
    "M2 12a10 10 0 1 0 20 0a10 10 0 1 0 -20 0z M12 16v-4 M12 8h.01";

inline constexpr const char* TRIANGLE_ALERT =
    "M0 0 m21.73 18-8-14a2 2 0 0 0-3.48 0l-8 14A2 2 0 0 0 4 21h16a2 2 0 0 0 1.73-3 M12 9v4 M12 17h.01";

inline constexpr const char* CIRCLE_ALERT =
    "M2 12a10 10 0 1 0 20 0a10 10 0 1 0 -20 0z M12 8L12 12 M12 16L12.01 16";

inline constexpr const char* CLOCK =
    "M2 12a10 10 0 1 0 20 0a10 10 0 1 0 -20 0z M12 6v6l4 2";

inline constexpr const char* ALARM_CLOCK_CHECK =
    "M4 13a8 8 0 1 0 16 0a8 8 0 1 0 -16 0z M5 3 2 6 M0 0 m22 6-3-3 M6.38 18.7 4 21 M17.64 18.67 20 21 M0 "
    "0 m9 13 2 2 4-4";

inline constexpr const char* MENU =
    "M4 5h16 M4 12h16 M4 19h16";

inline constexpr const char* CHEVRON_RIGHT =
    "M0 0 m9 18 6-6-6-6";

inline constexpr const char* CHEVRON_DOWN =
    "M0 0 m6 9 6 6 6-6";

inline constexpr const char* SHIELD =
    "M20 13c0 5-3.5 7.5-7.66 8.95a1 1 0 0 1-.67-.01C7.5 20.5 4 18 4 13V6a1 1 0 0 1 1-1c2 0 4.5-1.2 "
    "6.24-2.72a1.17 1.17 0 0 1 1.52 0C14.51 3.81 17 5 19 5a1 1 0 0 1 1 1z";

inline constexpr const char* TIMER =
    "M10 2L14 2 M12 14L15 11 M4 14a8 8 0 1 0 16 0a8 8 0 1 0 -16 0z";

inline constexpr const char* VOLUME_2 =
    "M11 4.702a.705.705 0 0 0-1.203-.498L6.413 7.587A1.4 1.4 0 0 1 5.416 8H3a1 1 0 0 0-1 1v6a1 1 0 0 0 1 "
    "1h2.416a1.4 1.4 0 0 1 .997.413l3.383 3.384A.705.705 0 0 0 11 19.298z M16 9a5 5 0 0 1 0 6 M19.364 "
    "18.364a9 9 0 0 0 0-12.728";

inline constexpr const char* ACTIVITY =
    "M22 12h-2.48a2 2 0 0 0-1.93 1.46l-2.35 8.36a.25.25 0 0 1-.48 0L9.24 2.18a.25.25 0 0 0-.48 0l-2.35 "
    "8.36A2 2 0 0 1 4.49 12H2";

inline constexpr const char* SCAN =
    "M3 7V5a2 2 0 0 1 2-2h2 M17 3h2a2 2 0 0 1 2 2v2 M21 17v2a2 2 0 0 1-2 2h-2 M7 21H5a2 2 0 0 1-2-2v-2";

inline constexpr const char* SETTINGS =
    "M9.671 4.136a2.34 2.34 0 0 1 4.659 0 2.34 2.34 0 0 0 3.319 1.915 2.34 2.34 0 0 1 2.33 4.033 2.34 "
    "2.34 0 0 0 0 3.831 2.34 2.34 0 0 1-2.33 4.033 2.34 2.34 0 0 0-3.319 1.915 2.34 2.34 0 0 1-4.659 0 "
    "2.34 2.34 0 0 0-3.32-1.915 2.34 2.34 0 0 1-2.33-4.033 2.34 2.34 0 0 0 0-3.831A2.34 2.34 0 0 1 6.35 "
    "6.051a2.34 2.34 0 0 0 3.319-1.915 M9 12a3 3 0 1 0 6 0a3 3 0 1 0 -6 0z";

// 键盘页导航图标（Lucide keyboard）：圆角矩形盘体 + 两排按键点 + 空格条。
inline constexpr const char* KEYBOARD =
    "M20 4H4a2 2 0 0 0-2 2v12a2 2 0 0 0 2 2h16a2 2 0 0 0 2-2V6a2 2 0 0 0-2-2z "
    "M6 8h.01 M10 8h.01 M14 8h.01 M18 8h.01 "
    "M6 12h.01 M10 12h.01 M14 12h.01 M18 12h.01 M8 16h8";


}  // namespace gui::lucide_icons
