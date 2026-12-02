// 悬停占用提示的**纯逻辑**部分：把光标下的那个按钮分成三类。
//
// 为什么需要它：任务栏上除了「最小化的应用」，还有一大批系统按钮 —— 显示隐藏的图标（通知区
// 溢出箭头）、开始、搜索、任务视图、通知区那一排（网络 / 音量 / 电源 / 输入法）以及时钟。
// 它们都没有对应的用户进程，硬算子只会得到一张写着「未采集到该程序的占用」的卡片：对用户
// 毫无意义，还正好挡住同一位置的任务栏预览浮层（用户报的就是这条）。这些一律不弹。
//
// 3.20.6 起再把「通知区里那些**第三方应用**的托盘图标」（微信 / Clash Verge / Twinkle Tray…）
// 单独分出来 —— 它们能看占用是有意义的，但不该跟主开关绑在一起（常驻行为默认关的既有约定，
// 见 3.20.2），因此由一个独立开关控制。
//
// 判据取**四个可观测信号**，任一命中即视为系统图标。缺任何一个都会漏掉某一类：
//   1. 元素在**通知区容器**的子树里（祖先链上有 TrayNotifyWnd / SysPager）—— 覆盖最广、
//      也最不依赖版本与语言：溢出区箭头、网络 / 音量 / 电源 / 输入法 / 时钟，以及第三方
//      托盘图标全在里面；任务栏应用按钮挂在 XAML 岛那个窗口下，不会被它误伤。
//      它只回答「是不是通知区里的东西」，托盘图标与系统图标靠下面几条再分；
//   2. ClassName 属于任务栏系统按钮那几类（Start / TrayButton / IMEModeButton /
//      InputIndicatorButton / TrayShowDesktopButtonWClass）；
//   3. 无障碍名字的主名命中系统名单 —— 这条覆盖 Win10 与其它语言：那里的类名与
//      AutomationId 都和 Win11 不同，但名字始终是系统固定文案（"显示隐藏的图标" /
//      "Show hidden icons"）；
//   4. 名字形如时间 / 日期（时钟），或提到「（无）Internet 访问 / 未连接」（网络图标 ——
//      它的名字是「<SSID> Internet 访问」，主名取不到「网络」）；
//   5. 名字是**电量状态串**（3.20.11：电源图标的无障碍名字是「95% 可用(已接通电源)」，
//      主名切成「95%」，前四条一条都接不住，见 looks_like_battery_status）。
//
// **不按屏幕位置判**：位置随系统版本、任务栏对齐方式（居中 / 左对齐）、多屏与自动隐藏而变，
// 猜位置会把真应用一起滤掉 —— 漏弹一个应用的提示比多弹一张系统图标的卡片糟得多。
//
// 四条信号之上还有一道**前置闸**（3.20.8）：光标下的 Win32 窗口必须先被认成「任务栏
// 表面」（类名命中白名单 **且** 属主是 explorer.exe，见 is_taskbar_surface）。它拦的是
// 「把应用内容当成任务栏」——应用商店里的 CoreWindow 与任务栏的 CoreWindow 类名相同，
// 只能靠属主区分；那类误判发生在进到这里之前，四条信号一条都用不上。
//
// 还有一条**兜底**（3.20.10）：Win10 的通知区图标不是 UIA 的 Button（网络 / 音量 / 电源
// 是 ToolbarWindow32 的 item），命中不到按钮时「保留上一拍」会让上一张卡片赖在通知区不走
// —— 因此光标落在通知区宿主窗口上时直接清掉残留卡片（is_notification_area_host_class）。
// 它只在拿不到 Button 时生效，不影响第三方托盘图标该不该弹。
//
// 本头不 include <windows.h> / GDI+，可由 test_taskbar_tip_math 独立链接回归；
// 单测里钉的用例是本机 Win11 任务栏**真实抓取**的那一份名字 / 类名 / AutomationId。
#pragma once

#include <cstddef>
#include <string_view>

namespace gui {
namespace taskbar_tip_math {

// ── 字符分类（UIA 名字里会混进这些装饰与分隔符）──

inline bool is_ascii_space(wchar_t c) {
  return c == L' ' || c == L'\t' || c == L'\r' || c == L'\n';
}

// 系统补在名字首尾的装饰：空白、全角空格、各种方向的箭头 / 折角。
// 例：「通知 V 形」的「V 形」、「显示隐藏的图标 ⌄」尾部那个折角。
inline bool is_decor(wchar_t c) {
  return is_ascii_space(c) || c == L'\u3000' || c == L'˅' || c == L'ˇ' || c == L'⌄' ||
         c == L'⌃' || c == L'▾' || c == L'▴' || c == L'∨' || c == L'∧' || c == L'▲' ||
         c == L'▼' || c == L'…';
}

// 主名与「系统补的描述」之间的分隔符。「网络  Internet 访问」的「Internet 访问」、
// 「扬声器: 静音」的「静音」、「操作中心，没有新通知(关闭)」的后半句都从这里切开。
inline bool is_separator(wchar_t c) {
  return is_decor(c) || c == L'，' || c == L',' || c == L'（' || c == L'(' || c == L'：' ||
         c == L':' || c == L'·' || c == L'•' || c == L'；' || c == L';' || c == L'|';
}

// 去掉首尾装饰，得到「有效名字」（内部的分隔符保留）。
inline std::wstring_view trim_decor(std::wstring_view name) {
  while (!name.empty() && is_decor(name.front())) name.remove_prefix(1);
  while (!name.empty() && is_decor(name.back())) name.remove_suffix(1);
  return name;
}

// 无障碍名字的第一行（多行 tooltip 只把第一行当「名字」，见 gui/taskbar_tip.cpp 的
// first_line：卡片只有一行标题的位置，多行会压到参数行上）。
//
// **分类必须看全文**（3.20.11）：网络图标的无障碍名字是「<SSID>\r\nInternet 访问」，
// 「Internet 访问」在第二行 —— 只把第一行送进 classify，「网络」这半句就永远认不出来，
// 卡片会顶着一张 SSID 弹出来（用户报的第二张截图：标题是 DSJ，参数行写「未采集到」）。
inline std::wstring_view first_line_view(std::wstring_view text) {
  const std::size_t pos = text.find_first_of(L"\r\n");
  return pos == std::wstring_view::npos ? text : text.substr(0, pos);
}

// 名字的**主名**：trim 之后截断到第一个分隔符之前。
//   "通知 V 形"                     → "通知"
//   "扬声器: 静音"                   → "扬声器"
//   "操作中心，没有新通知(关闭)"        → "操作中心"
//   "显示隐藏的图标"                 → "显示隐藏的图标"（无分隔符，整串）
//   "Microsoft Edge"                → "Microsoft"（不是系统项，主名不命中名单即可）
inline std::wstring_view primary_token(std::wstring_view name) {
  name = trim_decor(name);
  for (std::size_t i = 0; i < name.size(); ++i) {
    if (is_separator(name[i])) return name.substr(0, i);
  }
  return name;
}

// ── 比较 ──

inline wchar_t lower_ascii(wchar_t c) {
  return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c - L'A' + L'a') : c;
}

// 逐字符比较：ASCII 不区分大小写，其余按原值（中文系统文案本来就是精确匹配）。
inline bool equals_ascii_ci(std::wstring_view a, std::wstring_view b) {
  if (a.size() != b.size()) return false;
  for (std::size_t i = 0; i < a.size(); ++i) {
    if (lower_ascii(a[i]) != lower_ascii(b[i])) return false;
  }
  return true;
}

inline bool starts_with(std::wstring_view text, std::wstring_view prefix) {
  return text.size() >= prefix.size() && text.compare(0, prefix.size(), prefix) == 0;
}

inline bool starts_with_ascii_ci(std::wstring_view text, std::wstring_view prefix) {
  if (text.size() < prefix.size()) return false;
  return equals_ascii_ci(text.substr(0, prefix.size()), prefix);
}

// text 里是否出现独立的英文单词 word（大小写不敏感，两侧必须是非字母：空格 / 标点 / 汉字 /
// 串首串尾）。比「包含」严一点，是为了不把 "Clockify" 这种应用名当成时钟。
inline bool contains_ascii_word_ci(std::wstring_view text, std::wstring_view word) {
  if (word.empty() || text.size() < word.size()) return false;
  const auto is_letter = [](wchar_t c) {
    return (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z');
  };
  for (std::size_t i = 0; i + word.size() <= text.size(); ++i) {
    if (!equals_ascii_ci(text.substr(i, word.size()), word)) continue;
    const bool left_ok = i == 0 || !is_letter(text[i - 1]);
    const bool right_ok = i + word.size() == text.size() || !is_letter(text[i + word.size()]);
    if (left_ok && right_ok) return true;
  }
  return false;
}

// ── 三个信号 ──

// 信号 1：通知区图标（Win11 里 id 形如 "Item 1"…"Item N"；任务栏应用按钮没有 id）。
inline bool is_tray_icon_id(std::wstring_view automation_id) {
  return starts_with(automation_id, L"Item ");
}

// 信号 2：任务栏系统按钮的类名（Win11 实测）。**只列系统那几个**：应用按钮的类名是空的，
// 而 Win10 之类的版本里任务列表自己有类名（MSTaskListWClass 之类），加进来就会把应用滤掉。
inline bool is_system_class(std::wstring_view class_name) {
  static const wchar_t* const kClasses[] = {
      L"Start",                        // 开始
      L"TrayButton",                   // 搜索 / 操作中心 / 通知区按钮
      L"TrayClockWClass",              // 时钟（Win11 实测；比按名字认更稳，不吃语言与写法差异）
      L"IMEModeButton",                // 输入法模式图标
      L"InputIndicatorButton",         // 任务栏输入指示
      L"TrayShowDesktopButtonWClass",  // 显示桌面
  };
  for (const wchar_t* candidate : kClasses) {
    if (equals_ascii_ci(class_name, candidate)) return true;
  }
  return false;
}

// 名字里是否只有 ASCII（用于区分中文条目与英文条目的匹配口径）。
inline bool is_ascii_only(std::wstring_view text) {
  for (wchar_t c : text) {
    if (c > 0x7F) return false;
  }
  return true;
}

// 信号 3a：系统按钮名字的精确名单。中英各一份，互为兜底。
//
// 匹配口径刻意分两种：
//   · 中文条目按**主名**匹配 —— 中文系统名字后面常跟状态（「扬声器: 静音」、
//     「操作中心，没有新通知(关闭)」），主名才是那个固定文案；而以「扬声器」「操作中心」
//     开头的应用窗口标题基本不存在，误滤风险可以忽略。
//   · 英文条目按**整名**匹配 —— 它们大多是普通英文单词（Start / Search / Chat / Sound /
//     Power…），按主名匹配会把「Start menu settings」「Search results」这类窗口标题一起
//     滤掉，那是实打实的误伤；多词的（"Show hidden icons"）本来就会被主名切分切开。
inline bool name_in_exact_list(std::wstring_view name, std::wstring_view token) {
  static const wchar_t* const kNames[] = {
      // 通知区 / 溢出区
      L"显示隐藏的图标", L"隐藏的图标", L"系统托盘溢出", L"Show hidden icons", L"Hidden icons",
      L"System tray overflow",
      L"通知", L"通知中心", L"Notifications", L"操作中心", L"Action center",
      L"网络", L"Network", L"Internet 访问", L"Internet access", L"未连接", L"Not connected",
      // 电源 / 网络这两族在别的连接方式与语言下文案会变（3.20.10 补的）：有线是「以太网」/
      // 「本地连接」，无线是「Wi-Fi」/「无线网络连接」/「WLAN」，飞行模式与节能模式
      // 也各占一个通知区位置。逐个补是因为漏掉哪一个，那个图标上就会留一张空卡片。
      L"以太网", L"本地连接", L"无线网络连接", L"Wi-Fi", L"WLAN", L"Ethernet",
      L"飞行模式", L"Airplane mode", L"节能", L"电源和电池",
      L"音量", L"Volume", L"扬声器", L"Speakers", L"声音", L"Sound",
      L"电源", L"Power", L"电池", L"Battery", L"麦克风", L"Microphone",
      L"输入法", L"键盘", L"Keyboard", L"语言", L"Language", L"输入指示",
      // 时钟那一族**不在这里**：它只在通知区语境里判（见 looks_like_clock 的调用处）——
      // 应用窗口标题里出现「时钟 / 日期 / 时间」的并不少（Windows 时钟应用本体、定时器、
      // 截图工具），在任务栏按钮上按名字误判会让用户看不到本该看到的占用。
      L"时间和日期", L"Time and date", L"日期和时间",
      L"任务栏", L"Taskbar",
      // 任务栏左端
      L"开始", L"Start", L"搜索", L"Search", L"任务视图", L"Task view", L"TaskView",
      L"小组件", L"Widgets", L"聊天", L"Chat", L"人脉", L"People",
      L"显示桌面", L"显示桌面按钮", L"Show desktop", L"Show desktop button",
  };
  for (const wchar_t* candidate : kNames) {
    if (is_ascii_only(candidate)) {
      if (equals_ascii_ci(name, candidate)) return true;
    } else if (equals_ascii_ci(token, candidate)) {
      return true;
    }
  }
  return false;
}

// 信号 3b：这几族的**状态会跟在名字后面**（"电量充满(100%)" / "电池已接通电源" /
// "网络  Internet 访问" / "扬声器: 静音"），精确名单认不出来，因此按前缀认。
// 只收「不可能出现在应用窗口标题开头」的词：真出现（例如「通知服务」这种工具窗口），
// 代价也只是它不弹提示 —— 而这类窗口本来也不在「最小化的应用」这个手势的意图里。
//
// 英文只收**多词短语**（"Show hidden icons"、"Task view"…）：单词前缀会误伤
// "Start menu settings" 这类标题。英文网络图标的名字是「<SSID> Internet access」，
// 短语在尾巴上，这里不猜它 —— 它由 AutomationId 那条信号兜（Win11 实测 id=Item N）。
inline bool name_has_system_prefix(std::wstring_view name, std::wstring_view token) {
  static const wchar_t* const kCjkPrefixes[] = {
      L"电量", L"电池", L"电源", L"网络", L"音量", L"扬声器", L"声音", L"麦克风",
      L"输入法", L"输入指示", L"操作中心", L"通知", L"任务栏",
      // 「时钟」不在这里：它归 looks_like_clock，且只在通知区语境里生效（否则
      // 「时钟 - 计时器」这种应用窗口标题会被当成系统图标）。
  };
  for (const wchar_t* prefix : kCjkPrefixes) {
    if (starts_with(token, prefix)) return true;
  }
  static const wchar_t* const kAsciiPhrasePrefixes[] = {
      L"Show hidden icons", L"Hidden icons", L"System tray overflow", L"Show desktop",
      L"Task view", L"Time and date", L"Action center", L"Show desktop button",
  };
  for (const wchar_t* prefix : kAsciiPhrasePrefixes) {
    if (starts_with_ascii_ci(name, prefix)) return true;
  }
  return false;
}

// 一段文本是不是「时间 / 日期」形状：只由数字与时间 / 日期符号组成，且至少出现一个日期符号。
// 日期符号收 ':' '/' '.' 与中文的 年/月/日/号（"2026年10月16日" 也认）—— 只收数字不收汉字
// 会把日期那半截判成「不是时间」，于是时钟又漏了。
inline bool segment_looks_like_datetime(std::wstring_view text) {
  bool has_digit = false;
  bool has_mark = false;
  for (wchar_t c : text) {
    if (c >= L'0' && c <= L'9') {
      has_digit = true;
      continue;
    }
    if (c == L':' || c == L'/' || c == L'.') {
      has_mark = true;
      continue;
    }
    if (c == L'年' || c == L'月' || c == L'日' || c == L'号') {
      has_mark = true;
      continue;
    }
    if (c == L'-' || c == L'，' || c == L',' || c == L'\u3000' || is_ascii_space(c) ||
        c == L'(' || c == L')' || c == L'（' || c == L'）') {
      continue;
    }
    return false;  // 出现别的字符（字母 / 其它汉字）→ 不是时间形状
  }
  return has_digit && has_mark;
}

// 时钟（Win11 那个「时间 + 操作中心」按钮）。
//
// 实测它的名字是 **「系统时钟, 18:41:12」**：主名取到的是「系统时钟」而不是「时钟」，
// 只按形状判又因为前面那四个汉字当场落空 —— 于是 3.20.6 把它当成了第三方托盘图标，
// 开关一开就弹出一张「未采集到该程序的占用」（用户报的就是这条）。三条判据一起上：
//   ① 名字里出现「时钟」；② 英文以 clock 结尾（"System clock, 18:41"）；
//   ③ 任何**一段**（按分隔符切）本身是时间 / 日期形状（"18:41:12"、"2026年10月16日"）。
// 仍保留「不许出现别的字母汉字」这道闸：段里混进正文（"2026/10/16 报表"）就不算时钟 ——
// 误伤的代价恰恰是用户最想看的那个应用的提示不再弹出。
inline bool looks_like_clock(std::wstring_view name) {
  const std::wstring_view trimmed = trim_decor(name);
  if (trimmed.find(L"时钟") != std::wstring_view::npos) return true;
  if (contains_ascii_word_ci(trimmed, L"clock")) return true;
  // 逐段看形状。切分**不能**用 is_separator：它把 ':' 也当分隔符，而 "18:41:12" 正是被它
  // 切成 "18" 与 "41" 之后两边都不像时间的（这条写错过一次，时钟于是又漏了）。
  // 时间 / 日期里的 ':' '：' '.' '/' 都是内容，只有空白与装饰、逗号、分号、括号才是段边界。
  std::size_t start = 0;
  for (std::size_t i = 0; i <= trimmed.size(); ++i) {
    const bool boundary =
        i == trimmed.size() ||
        (is_separator(trimmed[i]) && trimmed[i] != L':' && trimmed[i] != L'：');
    if (!boundary) continue;
    if (segment_looks_like_datetime(trimmed.substr(start, i - start))) return true;
    start = i + 1;
  }
  return false;
}

// 通知区「网络」图标的名字是「<SSID> Internet 访问」（无线网络 SSID 打头，中文系统里
// 甚至是 "DSJ\r\nInternet 访问"），主名取不到「网络」两个字，前缀名单也接不住 ——
// 只能按**包含**认这句系统文案。应用托盘图标不会起这种名字。
inline bool name_mentions_network_status(std::wstring_view name) {
  static const wchar_t* const kPhrases[] = {
      L"Internet 访问", L"Internet access", L"无 Internet 访问", L"未连接", L"Not connected",
      L"受限", L"No internet",
  };
  for (const wchar_t* phrase : kPhrases) {
    if (name.find(phrase) != std::wstring_view::npos) return true;
  }
  return false;
}

// 电源 / 电池图标的名字是**状态串**，不是「电池」两个字（3.20.11 实测，用户截图里那张
// 卡片的标题就是它）：中文「95% 可用(已接通电源)」「还剩 2 小时 15 分(95%)」；英文
// 「95% available (plugged in)」「Battery: 95%」。主名按分隔符一切就成了「95%」，
// 精确名单与「电池 / 电源」前缀都接不住 —— 于是弹出一张「未采集到该程序的占用」。
//
// 判据收得很紧（四条任一命中），因为**不能要求通知区语境**：实测这两个图标拿不到
// in_tray_area（`ToolbarWindow32` 的 item 在 UIA 里没有祖先链），按语境 gate 就会漏。
//   · 以「数字 + %」打头 —— Windows 的电池图标一律这么写，应用标题不会这么起头；
//   · 含 Windows 专用电源短语（已接通电源 / 使用电池 / 正在充电 / plugged in…）；
//   · 以「还剩 / 剩余」打头且带百分比；
//   · 含 battery 这个词并带百分比或 plugged / charging / remaining / available —— 挡住
//     英文系统，同时放过「Battery Mode」这类第三方工具（它没有那些状态词）。
inline bool looks_like_battery_status(std::wstring_view name) {
  const std::wstring_view trimmed = trim_decor(name);
  if (trimmed.empty()) return false;

  const bool has_percent = trimmed.find(L'%') != std::wstring_view::npos ||
                           trimmed.find(L'％') != std::wstring_view::npos;

  // ① 打头就是百分比（"95% …" / "100％…"）
  std::size_t digits = 0;
  while (digits < trimmed.size() && trimmed[digits] >= L'0' && trimmed[digits] <= L'9') ++digits;
  if (digits > 0 && digits < trimmed.size() &&
      (trimmed[digits] == L'%' || trimmed[digits] == L'％')) {
    return true;
  }

  // ② Windows 专用电源短语
  static const wchar_t* const kPhrases[] = {
      L"已接通电源", L"接通电源", L"使用电池", L"正在充电", L"电池已充满",
  };
  for (const wchar_t* phrase : kPhrases) {
    if (trimmed.find(phrase) != std::wstring_view::npos) return true;
  }
  static const wchar_t* const kAsciiPhrases[] = {
      L"plugged in", L"on battery", L"fully charged",
  };
  for (const wchar_t* phrase : kAsciiPhrases) {
    if (contains_ascii_word_ci(trimmed, phrase)) return true;
  }

  // ③ 剩余时间口径："还剩 2 小时 15 分(95%)"
  if (has_percent && (starts_with(trimmed, L"还剩") || starts_with(trimmed, L"剩余"))) return true;

  // ④ 英文："Battery: 95%" / "Battery remaining"
  if (contains_ascii_word_ci(trimmed, L"battery") &&
      (has_percent || contains_ascii_word_ci(trimmed, L"charging") ||
       contains_ascii_word_ci(trimmed, L"remaining") ||
       contains_ascii_word_ci(trimmed, L"available"))) {
    return true;
  }
  return false;
}

// ── 「这个 Win32 窗口算不算任务栏表面」──
//
// 判据是**两个信号的与**：类名在任务栏白名单里，且窗口属于桌面 shell（explorer.exe）。
// 只按类名不够 —— 白名单里的 "Windows.UI.Core.CoreWindow" 是 UWP 应用的**内容窗口**
// 类名（微软应用商店 / 设置 / 照片 / 计算器里都有），只按类名判会把「光标划过任意 UWP
// 应用的内容」当成「停在任务栏上」，UIA 随即命中应用里的某个 Button 并弹出一张占用卡片
// （3.20.8 用户报的「鼠标浮动到 Microsoft Store 内容上出现浮窗」正是这条；只修商店不够，
// 同一个类名在所有 UWP 应用里都成立）。属主由调用方查 Win32 拿，这里只做纯判断 ——
// 两个信号的组合被单测钉住，以后往白名单里加类名时也必须回答「它是不是 shell 的窗口」。
inline bool is_taskbar_host_class(std::wstring_view class_name) {
  static const wchar_t* const kClasses[] = {
      L"Shell_TrayWnd",                // 主屏任务栏
      L"Shell_SecondaryTrayWnd",       // 副屏任务栏
      L"TaskListThumbnailWnd",         // 缩略图浮出控件（Win10）
      L"XamlExplorerHostIslandWindow", // Win11 任务栏 XAML 宿主
      L"Windows.UI.Core.CoreWindow",   // Win11 任务栏内容窗口（UWP 应用里同名，靠属主区分）
      // 「显示隐藏的图标」展开后那个面板（Win7 起就是这个名字）。缺了它整个面板都被判成
      // 「光标不在任务栏上」，检测连 UIA 都不问 —— 用户报的「展开的最小化图标不弹卡片」
      // 就是这个（实测面板里的图标是 Button，带名字，例如 '小米游戏盒子'）。
      L"NotifyIconOverflowWindow",
  };
  for (const wchar_t* candidate : kClasses) {
    if (equals_ascii_ci(class_name, candidate)) return true;
  }
  return false;
}

// 光标下的窗口是不是任务栏表面。owned_by_shell 由调用方用 Win32 判定（见
// gui/taskbar_tip.cpp 的 owned_by_shell：属主 pid == GetShellWindow() 的 pid）。
inline bool is_taskbar_surface(std::wstring_view class_name, bool owned_by_shell) {
  return owned_by_shell && is_taskbar_host_class(class_name);
}

// ── 通知区「系统图标那一带」的宿主窗口（3.20.10）──
//
// 判据的对象是**宿主窗口**，不是图标名字：Win10 的通知区图标根本不是 UIA 的 Button ——
// 网络 / 音量 / 电源是 ToolbarWindow32 这个工具栏的 item，UIA 命中（ElementFromPoint）只
// 会返回工具栏本身（实测 name='用户提示通知区域' cls='ToolbarWindow32'，链
// ToolbarWindow32 < SysPager < TrayNotifyWnd）。拿不到按钮，检测就按「保留上一拍」处理，
// 于是上一张别的应用卡片会一直停在通知区上 —— 用户看到的就是「电源、网络还在弹卡片」。
//
// 因此这条只在「命中不到按钮」时用来**清掉残留卡片**，不参与分类：真拿到 Button 的场合
// （Win11 的托盘图标是 Button / 溢出面板里的图标）仍交给上面四条信号，第三方的托盘图标
// 该弹还是弹（3.20.6 的独立开关）。溢出面板（NotifyIconOverflowWindow）是独立窗口、链上
// 没有 TrayNotifyWnd，不受影响。
inline bool is_notification_area_host_class(std::wstring_view class_name) {
  static const wchar_t* const kClasses[] = {
      L"TrayNotifyWnd",                // 通知区容器（网络 / 音量 / 电源 / 时钟 / 溢出箭头）
      L"SysPager",                     // 托盘工具栏的宿主
      L"TrayInputIndicatorWClass",     // 输入法指示条
      L"TrayClockWClass",              // 时钟
      L"TrayButton",                   // 操作中心 / 通知按钮
      L"TrayShowDesktopButtonWClass",  // 显示桌面
  };
  for (const wchar_t* candidate : kClasses) {
    if (equals_ascii_ci(class_name, candidate)) return true;
  }
  return false;
}

// ── 右击闩（3.20.9）──
//
// 右击任务栏按钮会弹出跳转列表，而卡片就贴在按钮正上方（WS_EX_TOPMOST）—— 不收起就会
// 盖住用户要点的那一条。做法是「右击即收起，并在光标离开右击点之前不再弹」，
// 「什么算离开」由这条纯函数定：**右键松开且移动距离达到 release_px**。
//
// 为什么必须要求「松开」：按住右键拖动时菜单还在，解闩早了卡片立刻弹回来压上去；
// 写成纯函数是为了把这一条钉进单测（`test_taskbar_tip_math`）。
inline bool right_click_latch_released(bool right_down, int moved_px, int release_px) {
  return !right_down && moved_px >= release_px;
}

// ── 悬停目标的类别 ──
enum class TargetKind {
  App,         // 任务栏上的应用按钮（本功能的正式目标）
  TrayIcon,    // 通知区里第三方应用的托盘图标（3.20.6 起由独立开关控制）
  SystemIcon,  // 系统图标：一律不弹
};

// 分类：
//   name / class_name / automation_id 直接来自 UIA 的 CurrentName / CurrentClassName /
//   CurrentAutomationId（后两个可能为空串）。**name 要传无障碍名字原文（可多行）**，
//   不能只传第一行 —— 网络图标的「Internet 访问」就在第二行；卡片上显示什么由调用方
//   另取第一行（3.20.11）。
//   in_tray_area = 光标下那个元素**在通知区容器的子树里**（祖先链上出现 TrayNotifyWnd /
//   SysPager）。通知区那一整块 —— 溢出箭头、网络 / 音量 / 电源 / 输入法 / 时钟，以及第三方
//   应用的托盘图标 —— 全在里面；任务栏上的应用按钮挂在 XAML 岛那个窗口下。
//
// 「通知区里放着的东西」要再分两类，这正是 3.20.6 要的东西：系统那几个（按类名 / 名字认）
// 永远不弹；剩下的（微信、Clash Verge、Twinkle Tray 这类第三方托盘图标）交给独立开关。
inline TargetKind classify(std::wstring_view name, std::wstring_view class_name,
                          std::wstring_view automation_id, bool in_tray_area) {
  if (is_system_class(class_name)) return TargetKind::SystemIcon;
  const bool tray_context = in_tray_area || is_tray_icon_id(automation_id);
  const std::wstring_view trimmed = trim_decor(name);
  const std::wstring_view token = primary_token(trimmed);
  if (!token.empty()) {
    if (name_in_exact_list(trimmed, token)) return TargetKind::SystemIcon;
    if (name_has_system_prefix(trimmed, token)) return TargetKind::SystemIcon;
    // 网络状态的认法必须看**全文**：名字是「<SSID>\r\nInternet 访问」，只看第一行就只剩
    // SSID（3.20.11 用户报的「标题是 DSJ」那张卡片）。
    if (name_mentions_network_status(trimmed)) return TargetKind::SystemIcon;
    // 电源 / 电池：状态串形状（见 looks_like_battery_status），不要求通知区语境。
    if (looks_like_battery_status(trimmed)) return TargetKind::SystemIcon;
    // 时钟只在**通知区语境**里判：它的判据全是「名字里有时间 / 时钟字样」，而应用窗口标题
    // 里出现日期或「时钟」二字的并不少（定时器、录屏 / 截图工具、Windows 时钟应用本体），
    // 在任务栏按钮上按这条误判，代价是用户看不到本该看到的那张卡片。
    // 只看第一行：多行 tooltip 的第二行常有「更新于 2026/10/16 14:38」这类时间，
    // 全文判会把第三方托盘图标误滤掉。
    if (tray_context && looks_like_clock(trim_decor(first_line_view(name)))) {
      return TargetKind::SystemIcon;
    }
  }
  if (tray_context) return TargetKind::TrayIcon;
  return TargetKind::App;
}

}  // namespace taskbar_tip_math
}  // namespace gui
