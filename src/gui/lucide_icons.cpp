// Lucide 图标路径数据（lucide-static 1.94.0）。
// 只搬运 24×24 viewBox 下的几何路径；<circle>/<rect>/<line>/<path> 已统一转成 path 数据，
// 由 gui/svg_path.cpp 按 SVG 规则解析，不修改图形本身。
#include "gui/lucide_icons.h"

namespace gui::lucide_icons {

const char* MOVE =
    "M12 2v20 "
    "M0 0 m15 19-3 3-3-3 "
    "M0 0 m19 9 3 3-3 3 "
    "M2 12h20 "
    "M0 0 m5 9-3 3 3 3 "
    "M0 0 m9 5 3-3 3 3";

const char* SQUARE =
    "M5 3h14a2 2 0 0 1 2 2v14a2 2 0 0 1 -2 2h-14a2 2 0 0 1 -2 -2v-14a2 2 0 0 1 2 -2z";

const char* CIRCLE =
    "M2 12a10 10 0 1 0 20 0a10 10 0 1 0 -20 0z";

const char* SLASH = "M22 2 2 22";

const char* ARROW_UP_RIGHT =
    "M7 7h10v10 "
    "M7 17 17 7";

const char* PENCIL =
    "M21.174 6.812a1 1 0 0 0-3.986-3.987L3.842 16.174a2 2 0 0 0-.5.83"
    "l-1.321 4.352a.5.5 0 0 0 .623.622l4.353-1.32a2 2 0 0 0 .83-.497z "
    "M0 0 m15 5 4 4";

const char* HIGHLIGHTER =
    "M0 0 m9 11-6 6v3h9l3-3 "
    "M0 0 m22 12-4.6 4.6a2 2 0 0 1-2.8 0l-5.2-5.2a2 2 0 0 1 0-2.8L14 4";

const char* GRID_3X3 =
    "M5 3h14a2 2 0 0 1 2 2v14a2 2 0 0 1 -2 2h-14a2 2 0 0 1 -2 -2v-14a2 2 0 0 1 2 -2z "
    "M3 9h18 "
    "M3 15h18 "
    "M9 3v18 "
    "M15 3v18";

const char* TYPE =
    "M12 4v16 "
    "M4 7V5a1 1 0 0 1 1-1h14a1 1 0 0 1 1 1v2 "
    "M9 20h6";

const char* CIRCLE_DOT =
    "M11 12a1 1 0 1 0 2 0a1 1 0 1 0 -2 0z "
    "M2 12a10 10 0 1 0 20 0a10 10 0 1 0 -20 0z";

const char* ZOOM_IN =
    "M3 11a8 8 0 1 0 16 0a8 8 0 1 0 -16 0z "
    "M21 21L16.65 16.65 "
    "M11 8L11 14 "
    "M8 11L14 11";

const char* UNDO_2 =
    "M9 14 4 9l5-5 "
    "M4 9h10.5a5.5 5.5 0 0 1 5.5 5.5 5.5 5.5 0 0 1-5.5 5.5H11";

const char* REDO_2 =
    "m15 14 5-5-5-5 "
    "M20 9H9.5A5.5 5.5 0 0 0 4 14.5 5.5 5.5 0 0 0 9.5 20H13";

const char* COPY =
    "M10 8h10a2 2 0 0 1 2 2v10a2 2 0 0 1 -2 2h-10a2 2 0 0 1 -2 -2v-10a2 2 0 0 1 2 -2z "
    "M4 16c-1.1 0-2-.9-2-2V4c0-1.1.9-2 2-2h10c1.1 0 2 .9 2 2";

const char* SAVE =
    "M15.2 3a2 2 0 0 1 1.4.6l3.8 3.8a2 2 0 0 1 .6 1.4V19a2 2 0 0 1-2 2H5a2 2 0 0 1-2-2V5"
    "a2 2 0 0 1 2-2z "
    "M17 21v-7a1 1 0 0 0-1-1H8a1 1 0 0 0-1 1v7 "
    "M7 3v4a1 1 0 0 0 1 1h7";

const char* PIN =
    "M12 17v5 "
    "M9 10.76a2 2 0 0 1-1.11 1.79l-1.78.9A2 2 0 0 0 5 15.24V16a1 1 0 0 0 1 1h12a1 1 0 0 0 "
    "1-1v-.76a2 2 0 0 0-1.11-1.79l-1.78-.9A2 2 0 0 1 15 10.76V7a1 1 0 0 1 1-1 2 2 0 0 0 "
    "0-4H8a2 2 0 0 0 0 4 1 1 0 0 1 1 1z";

const char* X =
    "M18 6 6 18 "
    "M0 0 m6 6 12 12";

const char* TRASH_2 =
    "M10 11v6 "
    "M14 11v6 "
    "M19 6v14a2 2 0 0 1-2 2H7a2 2 0 0 1-2-2V6 "
    "M3 6h18 "
    "M8 6V4a2 2 0 0 1 2-2h4a2 2 0 0 1 2 2v2";

}  // namespace gui::lucide_icons
