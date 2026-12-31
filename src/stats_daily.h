// 每日统计的纯逻辑层（3.43.0）。**不 include <windows.h>、不碰文件系统**，
// 可被 test_stats_daily 独立链接（与 plan_store.h / keyboard_heat_math.h 同一约定）。
// 文件读写（%APPDATA%\dormouse\stats_daily.json）在 gui/stats_host.cpp，走 config_store 的通用基元。
//
// 为什么单独一个 JSON 文件而不是塞进 config.toml：config.toml 是给人手改的配置（主题 / 开关），
// 而每日统计是持续增长的历史运行数据，混进去会让配置文件迅速不可读（与 plans.json 同一考虑）。
//
// 这里收口五类易错逻辑，每一条错了都只能靠「隔天再打开看看」才发现，因此必须有单测：
//   1) 日期算术（YYYYMMDD ± 天、跨月跨年、每月天数）：「近 7 天」的起点算错一天，图表最左
//      那根柱子就变成今天（重复）或空白，肉眼只会觉得「图表怪怪的」。
//   2) 区间聚合（近 7 天逐日 / 本月 1 日至今逐日 / 本年 1 月至今按月聚合）：漏掉的日期必须
//      补 0 点而不是跳过 —— 跳过会让折线把两天连成一条斜线，看起来像「那天也在打」。
//   3) 日均 / 峰值：日均的分母是**区间覆盖的自然天数**（本月 = 已过天数、本年 = 年内已过天数），
//      不是「有数据的天数」，否则刚装上的机器会显示一个虚高的日均。**今日档是小时粒度**：
//      24 个小时点只覆盖 1 天（日均 = 区间总计），峰值 = 最忙的那个小时 —— 语义差异写在
//      summarize 的头注释里。
//   4) 像素 → 米：照搬 Tools3000 的口径 px * 0.0254 / 96（1 英寸 = 0.0254 m、96 DPI 逻辑像素），
//      不要在这里改成按真实 DPI 换算 —— 那是每个显示器一套值，跨屏拖动的轨迹没法归一。
//   5) JSON 往返：字段缺失 / 类型不符 / 乱码一律回退默认值，**绝不抛异常**（恢复路径抛异常
//      等于程序起不来，代价远大于丢一天的历史）。今日档依赖的分小时计数（hourly）也走同一套
//      规则：旧文件缺这个键就按全 0（今日档画一条平的 0 线，点数仍是 24 个）。
//   6) 折线图悬浮提示的换算（3.43.x）：光标横向相对位置 → 最近点下标、浮卡的落位与翻转
//      （chart_tip_place）、占比分母（point_share_pct）。下标算错的表现是「浮卡显示的点与
//      光标下的点差一格」，落位算错则是「浮卡越出卡片被裁掉一半」—— 都只在悬停时才看得见，
//      而离屏截图连悬停都截不到，只能靠这里的单测兜住。
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "keyboard_heat_math.h"
#include "nlohmann/json.hpp"

namespace stats_daily {

// 一天的统计。键位分布（keymap）不在这里 —— 它只有「今天」有意义，单独放在 Store 里，
// 否则每天一条都背 1KB 的 VK 桶，历史一多就白搬。
//
// 鼠标点击逐键分开记（3.43.0 的「点击细分」需求）：左 / 右 / 中 / 侧键1 / 侧键2 五个按键
// 各自一列，滚轮另记 scrolls。**总数只算五个按键**（滚轮不是点击，与 Tools3000 的
// DailyStats 把 scrolls 与 left/rightClicks 分开记同一口径）。
struct DayStat {
  int day = 0;                    // YYYYMMDD（本地日期，与 keyboard_heat::encode_day 同编码）
  std::uint64_t keys = 0;         // 当日按键总数
  std::uint64_t left_clicks = 0;  // 当日鼠标左键点击数
  std::uint64_t right_clicks = 0; // 当日鼠标右键点击数
  std::uint64_t middle_clicks = 0;  // 当日鼠标中键点击数
  std::uint64_t x1_clicks = 0;      // 当日鼠标侧键1（XBUTTON1）点击数
  std::uint64_t x2_clicks = 0;      // 当日鼠标侧键2（XBUTTON2）点击数
  std::uint64_t scrolls = 0;        // 当日滚轮事件数（不区分上 / 下，不进 clicks()）
  double mouse_px = 0.0;            // 当日鼠标轨迹累计像素
  // 当日各小时按键数（3.43.x 今日档折线）：下标 = 本地小时 0..23。
  // 只有「今天」有意义（历史天不累计小时），旧文件缺这个键时按全 0 —— 今日档因此画一条平的
  // 0 线，点数仍是恒定的 24 个（缺数据也不能让 X 轴宽度随时间跳）。
  std::array<std::uint32_t, keyboard_heat::kHourCount> hourly{};

  std::uint64_t clicks() const {
    return left_clicks + right_clicks + middle_clicks + x1_clicks + x2_clicks;
  }
};

// 「今日鼠标点击」浮卡的一行。is_click = false 表示滚轮：它不计入「今日鼠标点击」总数，
// 因此也不显示占比（显示「占点击的 12%」会把两个不同量纲的东西混在一起）。
struct ClickRow {
  const char* label = "";
  std::uint64_t count = 0;
  bool is_click = true;
};

// 点击细分（顺序固定：左 / 右 / 中 / 侧键1 / 侧键2 / 滚轮）。
// 页面浮卡与单测共用这一份，避免「浮卡少一行侧键」这种只在悬停时才看得出的错。
inline std::vector<ClickRow> click_breakdown(const DayStat& d) {
  return {{"左键", d.left_clicks, true},  {"右键", d.right_clicks, true},
          {"中键", d.middle_clicks, true}, {"侧键1", d.x1_clicks, true},
          {"侧键2", d.x2_clicks, true},    {"滚轮", d.scrolls, false}};
}

struct Store {
  std::vector<DayStat> days;  // 按 day 升序，不含重复日期
  // 今天的 VK 分布（只有今天写盘）：重启后恢复热力图用，也让「今日按键数」接着上次累加。
  std::array<std::uint32_t, keyboard_heat::kVkCount> today_keymap{};
  int today_keymap_day = 0;  // today_keymap 所属日期（0 = 没有）
};

// ───────────────────────── 日期算术 ─────────────────────────
//
// 用 Howard Hinnant 的 days_from_civil / civil_from_days（公历、无时区），
// 只做「日期 ± 天」这一件事：自己写月份长度表在闰年上迟早写错。

inline std::int64_t days_from_civil(int y, int m, int d) {
  y -= (m <= 2) ? 1 : 0;
  const std::int64_t era = (y >= 0 ? y : y - 399) / 400;
  const std::int64_t yoe = static_cast<std::int64_t>(y) - era * 400;  // [0, 399]
  const std::int64_t doy =
      (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;  // [0, 365]
  const std::int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;  // [0, 146096]
  return era * 146097 + doe - 719468;
}

inline void civil_from_days(std::int64_t z, int* y, int* m, int* d) {
  z += 719468;
  const std::int64_t era = (z >= 0 ? z : z - 146096) / 146097;
  const std::int64_t doe = z - era * 146097;                                    // [0, 146096]
  const std::int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;  // [0, 399]
  const std::int64_t yy = yoe + era * 400;
  const std::int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);              // [0, 365]
  const std::int64_t mp = (5 * doy + 2) / 153;                                   // [0, 11]
  const std::int64_t dd = doy - (153 * mp + 2) / 5 + 1;                          // [1, 31]
  const std::int64_t mm = mp + (mp < 10 ? 3 : -9);                               // [1, 12]
  if (y != nullptr) *y = static_cast<int>(yy + (mm <= 2 ? 1 : 0));
  if (m != nullptr) *m = static_cast<int>(mm);
  if (d != nullptr) *d = static_cast<int>(dd);
}

inline int encode(int y, int m, int d) { return keyboard_heat::encode_day(y, m, d); }
inline int year_of(int day) { return day / 10000; }
inline int month_of(int day) { return (day / 100) % 100; }
inline int day_of_month(int day) { return day % 100; }

// 日期 ± delta 天。输入非法（<= 0）时原样返回 —— 调用方拿到的仍是同一个「无效日期」，
// 不会变成一个莫名其妙的有效日期。
inline int add_days(int day, int delta) {
  if (day <= 0) return day;
  const std::int64_t z =
      days_from_civil(year_of(day), month_of(day), day_of_month(day)) + delta;
  int y = 0, m = 0, d = 0;
  civil_from_days(z, &y, &m, &d);
  return encode(y, m, d);
}

inline int days_in_month(int y, int m) {
  if (m < 1 || m > 12) return 0;
  static constexpr int kDays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  if (m == 2) {
    const bool leap = (y % 4 == 0 && y % 100 != 0) || (y % 400 == 0);
    return leap ? 29 : 28;
  }
  return kDays[m - 1];
}

// ───────────────────────── 集合操作 ─────────────────────────

// 同日覆盖（保持按 day 升序）。页面与宿主都用它把实时计数并进当天条目。
inline void upsert(Store& s, const DayStat& d) {
  for (auto& it : s.days) {
    if (it.day == d.day) {
      it = d;
      return;
    }
  }
  const auto at = std::lower_bound(
      s.days.begin(), s.days.end(), d.day,
      [](const DayStat& a, int day) { return a.day < day; });
  s.days.insert(at, d);
}

inline const DayStat* find(const Store& s, int day) {
  for (const auto& it : s.days) {
    if (it.day == day) return &it;
  }
  return nullptr;
}

// 历史总按键数（所有已记录日期之和，含今天 —— 今天的条目由宿主按实时计数并进去）。
inline std::uint64_t total_keys(const Store& s) {
  std::uint64_t sum = 0;
  for (const auto& it : s.days) sum += it.keys;
  return sum;
}

// 清掉「不属于 keep_day」的 VK 分布：历史只留总数，今天的才需要逐键恢复（跨天时调用）。
inline void drop_keymap_unless(Store& s, int keep_day) {
  if (s.today_keymap_day == keep_day) return;
  s.today_keymap.fill(0);
  s.today_keymap_day = 0;
}

// ───────────────────────── JSON ─────────────────────────

// 落盘格式版本。3.43.x 新增的 hourly 是**可选字段**（缺键按全 0、全 0 时不写），旧文件与新
// 读端互相都吃得下，因此版本号不动 —— 升版本号只留给真正不兼容的结构变化。
inline constexpr int kSchemaVersion = 1;

inline nlohmann::json to_json(const Store& s) {
  nlohmann::json j = nlohmann::json::object();
  j["schemaVersion"] = kSchemaVersion;
  nlohmann::json days = nlohmann::json::array();
  for (const auto& d : s.days) {
    nlohmann::json item = nlohmann::json::object();
    item["day"] = d.day;
    item["keys"] = d.keys;
    item["leftClicks"] = d.left_clicks;
    item["rightClicks"] = d.right_clicks;
    item["middleClicks"] = d.middle_clicks;
    item["x1Clicks"] = d.x1_clicks;
    item["x2Clicks"] = d.x2_clicks;
    item["scrolls"] = d.scrolls;
    item["mousePx"] = d.mouse_px;
    // 分小时计数只有今天有意义（历史天不累计小时），全 0 时不写这个键：一天 24 个数，攒一年
    // 历史就是上万个数，白占文件。缺键读回来就是全 0，今日档照样画 24 个 0 点。
    bool any_hour = false;
    for (const std::uint32_t h : d.hourly) {
      if (h != 0) {
        any_hour = true;
        break;
      }
    }
    if (any_hour) {
      nlohmann::json hs = nlohmann::json::array();
      for (const std::uint32_t h : d.hourly) hs.push_back(h);
      item["hourly"] = hs;
    }
    // 只有今天的 VK 分布写盘：历史天的分布没人看，留着只会让文件一直长。
    if (d.day == s.today_keymap_day) {
      nlohmann::json km = nlohmann::json::object();
      for (int vk = 0; vk < keyboard_heat::kVkCount; ++vk) {
        if (s.today_keymap[static_cast<std::size_t>(vk)] == 0) continue;
        km[std::to_string(vk)] = s.today_keymap[static_cast<std::size_t>(vk)];
      }
      if (!km.empty()) item["keyMap"] = km;
    }
    days.push_back(item);
  }
  j["days"] = days;
  return j;
}

inline std::uint64_t json_any_u64(const nlohmann::json& v) {
  if (v.is_number_unsigned()) return v.get<std::uint64_t>();
  if (v.is_number_integer()) {
    const auto n = v.get<std::int64_t>();
    return n > 0 ? static_cast<std::uint64_t>(n) : 0;
  }
  if (v.is_number_float()) {
    const double f = v.get<double>();
    return f > 0.0 ? static_cast<std::uint64_t>(f) : 0;
  }
  return 0;
}

inline std::uint64_t json_u64(const nlohmann::json& j, const char* key) {
  if (!j.is_object() || !j.contains(key)) return 0;
  return json_any_u64(j.at(key));
}

inline double json_double(const nlohmann::json& j, const char* key) {
  if (!j.is_object() || !j.contains(key)) return 0.0;
  const auto& v = j.at(key);
  if (!v.is_number()) return 0.0;
  const double f = v.get<double>();
  return (std::isfinite(f) && f > 0.0) ? f : 0.0;
}

// 反序列化：任何字段缺失 / 类型不符 / 乱码一律跳过或回退默认，**绝不抛异常**。
inline Store from_json(const nlohmann::json& j) {
  Store s;
  if (!j.is_object() || !j.contains("days")) return s;
  const auto& days = j.at("days");
  if (!days.is_array()) return s;

  for (const auto& item : days) {
    if (!item.is_object()) continue;
    DayStat d;
    d.day = static_cast<int>(json_u64(item, "day"));
    // 非法日期（手改坏值）整条跳过：留着会让「近 7 天」的日期筛选多出一根莫名的柱子。
    if (d.day < 19000101 || month_of(d.day) < 1 || month_of(d.day) > 12 ||
        day_of_month(d.day) < 1) {
      continue;
    }
    d.keys = json_u64(item, "keys");
    d.left_clicks = json_u64(item, "leftClicks");
    d.right_clicks = json_u64(item, "rightClicks");
    // 3.43.0 之前的文件只有左 / 右两列：缺键按 0 处理（老历史照样读得进来）。
    d.middle_clicks = json_u64(item, "middleClicks");
    d.x1_clicks = json_u64(item, "x1Clicks");
    d.x2_clicks = json_u64(item, "x2Clicks");
    d.scrolls = json_u64(item, "scrolls");
    d.mouse_px = json_double(item, "mousePx");
    // 分小时计数（3.43.x）：缺键 / 不是数组一律按全 0（老文件照样读得进来）；数组短于 24 只填
    // 前几个、坏元素按 0 —— 与其它字段同一套「坏值容忍、绝不抛异常」风格。
    if (item.contains("hourly") && item.at("hourly").is_array()) {
      const auto& hs = item.at("hourly");
      for (std::size_t h = 0; h < d.hourly.size() && h < hs.size(); ++h) {
        d.hourly[h] = static_cast<std::uint32_t>(json_any_u64(hs.at(h)));
      }
    }
    upsert(s, d);

    if (item.contains("keyMap") && item.at("keyMap").is_object()) {
      for (const auto& entry : item.at("keyMap").items()) {
        int vk = -1;
        try {
          vk = std::stoi(entry.key());
        } catch (const std::exception&) {
          continue;  // 单条坏键跳过，保留当天其它数据
        }
        if (vk < 0 || vk >= keyboard_heat::kVkCount) continue;
        const std::uint64_t c = json_any_u64(entry.value());
        s.today_keymap[static_cast<std::size_t>(vk)] = static_cast<std::uint32_t>(c);
      }
      s.today_keymap_day = d.day;
    }
  }
  return s;
}

// ───────────────────────── 区间聚合 ─────────────────────────

// 今日 / 近 7 天 / 本月 / 本年（四档；后三档与 Tools3000 KeyStatsPage 的 rangeOptions 一致）。
enum class Range { Today = 0, Week = 1, Month = 2, Year = 3 };

inline int range_index(Range r) { return static_cast<int>(r); }
inline Range range_from_index(int index) {
  if (index == static_cast<int>(Range::Today)) return Range::Today;
  if (index == static_cast<int>(Range::Month)) return Range::Month;
  if (index == static_cast<int>(Range::Year)) return Range::Year;
  return Range::Week;  // 1 与越界都退近 7 天（默认档）；
}

// 图表上的一点。日粒度一天一点；月粒度（本年档）一个月一点；小时粒度（今日档）一小时一点。
struct Point {
  int day = 0;             // 日粒度 = 该天；月粒度 = 该月 1 日；小时粒度 = 今天
  std::string label;       // 轴标签（"01/02" / "1/2" / "3月" / "9时"）
  std::uint64_t keys = 0;
  int days_span = 1;       // 该点覆盖的自然天数（月粒度 = 该月已过天数）
  // 小时粒度（今日档）时 = 0..23，日 / 月粒度 = -1。summarize 靠它决定「日均的分母是 1 天」：
  // 24 个小时点不是 24 天，按点数累加会把今天的平均值除成 1/24。
  int hour = -1;
};

inline std::string two_digits(int v) {
  char buf[8];
  std::snprintf(buf, sizeof(buf), "%02d", v);
  return std::string(buf);
}

// 构建无断点的连续序列（缺数据的日期补 0 点，绝不跳过 —— 跳过会把两天连成一条斜线）。
inline std::vector<Point> build_series(const Store& s, Range range, int today) {
  std::vector<Point> pts;
  if (today <= 0) return pts;
  const int y = year_of(today);
  const int m = month_of(today);
  const int d = day_of_month(today);

  if (range == Range::Today) {
    // 今日档：按小时的 24 点序列（3.43.x）。原先只有一个点，看不出当天什么时候在打字。
    // 未来小时天然是 0（计数还没发生），照样画出来 —— 恒 24 点让 X 轴宽度不随时间跳动。
    // 标签用「0」..「23」而不是「0时」..「23时」：x_tick_indices 会保留倒数第二个刻度（22），
    // 它与被右缘钳制的 23 只隔约 31px，「N时」两个字宽正好撞上去（实测 800px 绘图区下糊成
    // 「22时时」），两位纯数字放得下。
    // 语义差异见 summarize：这里的「峰值」是**最忙的那个小时**，不是最多的一天。
    const DayStat* st = find(s, today);
    for (int h = 0; h < keyboard_heat::kHourCount; ++h) {
      Point pt;
      pt.day = today;
      pt.hour = h;
      pt.label = std::to_string(h);
      pt.keys = st ? st->hourly[static_cast<std::size_t>(h)] : 0;
      pt.days_span = 1;
      pts.push_back(pt);
    }
    return pts;
  }

  if (range == Range::Week) {
    for (int offset = 6; offset >= 0; --offset) {
      const int day = add_days(today, -offset);
      Point pt;
      pt.day = day;
      pt.label = two_digits(month_of(day)) + "/" + two_digits(day_of_month(day));
      const DayStat* st = find(s, day);
      pt.keys = st ? st->keys : 0;
      pt.days_span = 1;
      pts.push_back(pt);
    }
    return pts;
  }

  if (range == Range::Month) {
    for (int dd = 1; dd <= d; ++dd) {
      const int day = encode(y, m, dd);
      Point pt;
      pt.day = day;
      pt.label = std::to_string(m) + "/" + std::to_string(dd);
      const DayStat* st = find(s, day);
      pt.keys = st ? st->keys : 0;
      pt.days_span = 1;
      pts.push_back(pt);
    }
    return pts;
  }

  // 本年档：1 月至当前月，按自然月聚合。
  for (int mm = 1; mm <= m; ++mm) {
    const int span = (mm == m) ? d : days_in_month(y, mm);
    Point pt;
    pt.day = encode(y, mm, 1);
    pt.label = std::to_string(mm) + "月";
    pt.days_span = span;
    for (int dd = 1; dd <= span; ++dd) {
      const DayStat* st = find(s, encode(y, mm, dd));
      if (st) pt.keys += st->keys;
    }
    pts.push_back(pt);
  }
  return pts;
}

struct Summary {
  std::uint64_t total_keys = 0;
  std::uint64_t daily_avg = 0;  // 四舍五入的日均（分母是区间覆盖的自然天数）
  std::uint64_t peak_keys = 0;
  std::string peak_label;
};

// 汇总（区间总计 / 日均 / 峰值）。两处语义差异必须记牢，否则今日档的 KPI 会看起来自相矛盾：
//   · 日均的分母是**区间覆盖的自然天数**：日 / 月粒度按点的 days_span 累加（月粒度点带已过
//     天数），而**小时粒度的今日档整条序列只覆盖今天 1 天**（24 个小时点不是 24 天）——
//     于是今日档的日均恒等于区间总计，与近 7 天 / 本月 / 本年不同；
//   · 峰值是「最大的那个点」：日粒度 = 最多的一天，月粒度 = 最多的一个月，
//     **今日档 = 最忙的那个小时**（字段名仍是 peak_keys / peak_label，含义随粒度变）。
inline Summary summarize(const std::vector<Point>& pts) {
  Summary out;
  if (pts.empty()) return out;
  // 一条序列的粒度是统一的（build_series 按档位生成），取第一个点判定即可。
  const bool hourly = pts.front().hour >= 0;
  std::uint64_t total = 0;
  std::int64_t total_days = 0;
  out.peak_label = pts.front().label;
  for (const auto& pt : pts) {
    total += pt.keys;
    total_days += pt.days_span > 0 ? pt.days_span : 1;
    if (pt.keys > out.peak_keys) {
      out.peak_keys = pt.keys;
      out.peak_label = pt.label;
    }
  }
  if (hourly) total_days = 1;  // 小时粒度：整条序列只覆盖今天这一天
  out.total_keys = total;
  out.daily_avg = total_days > 0
                      ? (total + static_cast<std::uint64_t>(total_days) / 2) /
                            static_cast<std::uint64_t>(total_days)
                      : 0;
  return out;
}

// X 轴标签显示下标：永远保留首尾，中间均匀取，避免 30 个日期标签糊成一片。
inline std::vector<int> x_tick_indices(int count, int max_labels) {
  std::vector<int> out;
  if (count <= 0) return out;
  if (count == 1) {
    out.push_back(0);
    return out;
  }
  if (max_labels < 2) max_labels = 2;
  if (count <= max_labels) {
    for (int i = 0; i < count; ++i) out.push_back(i);
    return out;
  }
  const int step = (count - 1 + (max_labels - 2)) / (max_labels - 1);
  for (int i = 0; i < count - 1; i += step) out.push_back(i);
  // 倒数第二个刻度离末尾太近就去掉，否则会和最后一个标签重叠。
  if (!out.empty() && (count - 1 - out.back()) < std::max(1, step / 2)) out.pop_back();
  out.push_back(count - 1);
  return out;
}

// ───────────────────────── 悬浮提示（3.43.x）─────────────────────────
//
// 鼠标在绘图区里横向移动 → 定位最近的数据点 → 浮卡显示该点的标签与按键数。
// 这套换算收在这里（纯函数、有单测），页面只负责画：算错下标的表现是「浮卡显示的点
// 与光标下的点差一格」，而这种错在离屏截图里根本看不出来。

// 最近点下标：rel_x 是光标在绘图区里的横向相对位置（0 = 左边界、1 = 右边界）。
// 点沿 X 轴**等距**分布（与 build_series / draw_activity_chart 的 x_at 同一套：0 号贴左边、
// n-1 号贴右边），因此最近点 = 四舍五入后的等距下标。
// 返回 -1 只表示「没有可悬停的点」（空序列）——越界的 rel_x 一律钳到首 / 末点，
// 而不是返回 -1：光标刚滑出绘图区边缘一点点时，用户期待浮卡还停在首 / 末点上，
// 突然消失看起来像悬停坏了。
// 正中间（等距的 tie）取**靠左**那个点，与 Tools3000 KeyStatsPage 的 hoverIndex 扫描
// （严格小于才替换 → 先遇到的下标留下）同一口径。
inline int nearest_point_index(int count, double rel_x) {
  if (count <= 0) return -1;
  if (count == 1) return 0;  // 单点序列没有「最近」，恒命中它自己（浮卡不能因为点少就不弹）
  const double pos = rel_x * static_cast<double>(count - 1);
  if (!(pos > 0.0)) return 0;  // 含 NaN 与负值：一律退首点
  if (pos >= static_cast<double>(count - 1)) return count - 1;
  int idx = static_cast<int>(std::floor(pos));
  if (pos - static_cast<double>(idx) > 0.5) ++idx;
  return idx;
}

inline int nearest_point_index(const std::vector<Point>& pts, double rel_x) {
  return nearest_point_index(static_cast<int>(pts.size()), rel_x);
}

// 图表浮卡落位：默认挂在数据点**上方**居中，顶部放不下就向下翻转；最后再做一次钳制，
// 保证整张浮卡落在安全区内（绝不越出卡片 → 也就不会被内容裁剪区切掉）。
// 与 keyboard_heat::keycap_tip_place 同一套语义，只是翻转方向相反：图表点在绘图区里
// 越高的点越贴近卡片顶边，而浮卡放上面才不会盖住折线与 X 轴标签。
// safe_* 是安全区的四条内边界（调用方传「绘图区内边界 ∩ 内容可视区」）。
inline keyboard_heat::TipPoint chart_tip_place(float point_x, float point_y, float tip_w,
                                               float tip_h, float safe_left, float safe_top,
                                               float safe_right, float safe_bottom,
                                               float gap = 8.0f) {
  keyboard_heat::TipPoint pt;
  pt.x = point_x - tip_w * 0.5f;  // 水平以数据点为中心
  const float above = point_y - gap - tip_h;
  const float below = point_y + gap;
  pt.y = above;
  // 上方越界（点贴着安全区顶边）才向下翻转；上下都放不下时保持向上、由下面的钳制兜底，
  // 宁可盖住数据点本身，也不越出安全区（与键帽浮卡「顶部行保持向下」同一条取舍）。
  if (above < safe_top && below + tip_h <= safe_bottom) pt.y = below;

  const float max_x = safe_right - tip_w;
  if (pt.x > max_x) pt.x = max_x;
  if (pt.x < safe_left) pt.x = safe_left;
  const float max_y = safe_bottom - tip_h;
  if (pt.y > max_y) pt.y = max_y;
  if (pt.y < safe_top) pt.y = safe_top;
  return pt;
}

// 悬浮浮卡里「该点占区间总计的百分比」（0..100）。
// 分母恒为 summarize 的 total_keys —— **今日档也显示占比**，分母就是 24 个小时点之和
// （= 今天一天的按键数）。选它而不是「今日档隐藏占比」：小时点回答的是「这个小时占今天
// 的多少」，与日粒度「这一天占区间的多少」是同一个问题的两种粒度，同一口径即可，不必特判。
// （注意与 summarize 的日均口径区分：那里的分母是自然天数，24 个小时点不是 24 天，才需要
// 特判成 1 天；占比的分子分母同为按键数，没有这层陷阱。）
// total == 0 时返回 0：页面据此不画占比行（一整条 0 线上显示「占 0.0%」比不显示更怪）。
inline double point_share_pct(std::uint64_t keys, std::uint64_t total) {
  if (total == 0) return 0.0;
  return 100.0 * static_cast<double>(keys) / static_cast<double>(total);
}

// ───────────────────────── 换算与格式化 ─────────────────────────

// 像素 → 米。照搬 Tools3000（KeyStatsPage.tsx: `mouseDistance * (0.0254 / 96)`）：
// 1 英寸 = 0.0254 m、96 DPI 逻辑像素。刻意不按真实 DPI 换算 —— 那会让同一个轨迹在不同
// 显示器上得到不同的米数，跨屏拖动的累计值无法归一。
inline double pixels_to_meters(double px) { return px > 0.0 ? px * (0.0254 / 96.0) : 0.0; }

// 4 等分的整洁 Y 轴上限（400 / 2000 / 12000 这类），照搬 Tools3000 的 computeNiceYAxisMax。
// 直接用原始最大值会让刻度变成 3712 / 1856 这种读不出来的数。
inline double nice_y_max(double raw_max) {
  if (!(raw_max > 0.0) || !std::isfinite(raw_max)) return 100.0;
  const double step_raw = raw_max / 4.0;
  const double pow10 = std::pow(10.0, std::floor(std::log10(step_raw)));
  const double fraction = step_raw / pow10;
  double nice_fraction = 10.0;
  if (fraction <= 1.0) {
    nice_fraction = 1.0;
  } else if (fraction <= 1.5) {
    nice_fraction = 1.5;
  } else if (fraction <= 2.0) {
    nice_fraction = 2.0;
  } else if (fraction <= 2.5) {
    nice_fraction = 2.5;
  } else if (fraction <= 5.0) {
    nice_fraction = 5.0;
  } else if (fraction <= 7.5) {
    nice_fraction = 7.5;
  }
  return nice_fraction * pow10 * 4.0;
}

// 千分位整数（KPI 卡片用）。
inline std::string format_count(std::uint64_t value) {
  std::string digits = std::to_string(value);
  std::string out;
  const int n = static_cast<int>(digits.size());
  for (int i = 0; i < n; ++i) {
    if (i > 0 && (n - i) % 3 == 0) out.push_back(',');
    out.push_back(digits[static_cast<std::size_t>(i)]);
  }
  return out;
}

// Y 轴紧凑数值（大数值自动缩写成 320k / 1.2M，避免左侧挤占绘图区）。
inline std::string format_axis(double value) {
  const std::uint64_t rounded = value > 0.0 ? static_cast<std::uint64_t>(value + 0.5) : 0;
  char buf[32];
  if (rounded >= 1000000ULL) {
    const double m = static_cast<double>(rounded) / 1000000.0;
    const bool whole = (rounded % 1000000ULL) == 0;
    std::snprintf(buf, sizeof(buf), whole ? "%.0fM" : "%.1fM", m);
    return std::string(buf);
  }
  if (rounded >= 100000ULL) {
    std::snprintf(buf, sizeof(buf), "%.0fk", static_cast<double>(rounded) / 1000.0);
    return std::string(buf);
  }
  return format_count(rounded);
}

}  // namespace stats_daily
