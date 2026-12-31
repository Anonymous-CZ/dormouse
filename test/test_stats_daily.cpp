// 单元测试：每日统计纯逻辑（src/stats_daily.h）。
//
// 覆盖点（每一条都对应一个「只看截图 / 只在真机上隔天再看才发现」的症状）：
//   1) 日期算术：YYYYMMDD ± 天必须跨月跨年正确。算错一天，图表最左那根柱子会变成今天
//      （与最右重复）或者空一天 —— 肉眼只会觉得「图表怪怪的」。
//   2) 区间聚合补 0 点：区间里没有记录的日期必须留一个 0 点，绝不跳过 —— 跳过会让折线把
//      两天连成一条斜线，看起来像「那天也在打」。
//   3) 日均分母是**区间覆盖的自然天数**（本月 = 已过天数、本年 = 年内已过天数），不是
//      「有数据的天数」：用后者会让刚装好的机器显示一个虚高的日均。
//   4) 像素 → 米与点击细分口径：米换算照搬 Tools3000 的 px * 0.0254 / 96（按真实 DPI 换算
//      会让同一个轨迹在不同显示器上得到不同米数）；点击总数只含五个按键、滚轮不进总数。
//   5) JSON 往返：字段不丢、缺字段按 0、乱码 / 非法日期不抛异常（恢复路径抛异常 = 程序
//      起不来，代价远大于丢一天历史）。
//   6) 今日档的小时序列（3.43.x）：恒 24 个点（0 时..23 时，未来小时是 0 点而不是缺点）、
//      日均分母是 1 天（24 个小时点不是 24 天）、峰值取最大小时。点数或分母算错的表现是
//      「今日档的日均只有真实值的 1/24」「X 轴宽度随时间跳」—— 只在今日档才看得见。
//   7) 分小时计数的落盘（hourly）：旧文件缺这个键按全 0（今日档画平的 0 线，不是崩掉或
//      丢点），数组坏值 / 短数组 / 非数组一律容忍。
//   8) 折线图悬浮提示的换算（3.43.x）：最近点下标（空 / 单点 / 边界 / 两点正中取靠左）、
//      浮卡落位与翻转（顶部向下翻转、四周钳制在安全区内）、占比分母（四档统一用区间总计，
//      今日档的 24 点合计就是一天）。这三条错了都只在悬停时才看得见 —— 离屏截图连悬停
//      都截不到，只能靠这里的断言兜住。
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "stats_daily.h"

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

using namespace stats_daily;

void test_date_arithmetic() {
  CHECK(encode(2025, 3, 7) == 20250307, "encode 拼 YYYYMMDD");
  CHECK(add_days(20250307, 1) == 20250308, "普通 +1 天");
  CHECK(add_days(20250307, -1) == 20250306, "普通 -1 天");

  // 跨月 / 跨年：近 7 天的起点算错就在这两个边界上暴露。
  CHECK(add_days(20250301, -1) == 20250228, "跨月回退到 2 月末");
  CHECK(add_days(20240101, -1) == 20231231, "跨年回退到上年最后一天");
  CHECK(add_days(20241231, 1) == 20250101, "跨年进位到次年 1 月 1 日");
  CHECK(add_days(20240228, 1) == 20240229, "闰年 2 月 28 日次日是 29 日");
  CHECK(add_days(20240229, 1) == 20240301, "闰年 2 月 29 日次日是 3 月 1 日");
  CHECK(add_days(20250228, 1) == 20250301, "平年 2 月 28 日次日是 3 月 1 日");

  // 非法日期原样返回（调用方拿到的仍是「无效日期」，不会变成一个莫名的有效日期）。
  CHECK(add_days(0, -6) == 0, "非法日期不参与算术");

  CHECK(days_in_month(2024, 2) == 29, "闰年 2 月 29 天");
  CHECK(days_in_month(2025, 2) == 28, "平年 2 月 28 天");
  CHECK(days_in_month(2025, 12) == 31, "12 月 31 天");
  CHECK(days_in_month(2025, 13) == 0, "非法月份返回 0");
}

void test_series_week() {
  Store s;
  DayStat d;
  d.day = 20250307;
  d.keys = 100;
  upsert(s, d);

  const std::vector<Point> pts = build_series(s, Range::Week, 20250307);
  CHECK(pts.size() == 7, "近 7 天恒为 7 个点");
  CHECK(pts.front().day == 20250301, "最左是 6 天前");
  CHECK(pts.back().day == 20250307, "最右是今天");
  CHECK(pts.back().keys == 100, "今天取到记录值");
  // 中间 6 天都没记录：必须是 6 个 0 点而不是被跳过。
  std::uint64_t zero_pts = 0;
  for (std::size_t i = 0; i + 1 < pts.size(); ++i) {
    if (pts[i].keys == 0) ++zero_pts;
  }
  CHECK(zero_pts == 6, "没有记录的日期补 0 点而不是跳过");
  CHECK(pts.front().label == "03/01", "近 7 天标签是 MM/DD");
}

void test_series_month_and_year() {
  Store s;
  DayStat a;
  a.day = 20250305;
  a.keys = 40;
  upsert(s, a);
  DayStat b;
  b.day = 20250307;
  b.keys = 60;
  upsert(s, b);
  // 上个月的数据：本月档不该看见它，本年档要算进 3 月之外的那个月。
  DayStat c;
  c.day = 20250210;
  c.keys = 500;
  upsert(s, c);

  const std::vector<Point> month = build_series(s, Range::Month, 20250307);
  CHECK(month.size() == 7, "本月档只画 1 日到今天");
  CHECK(month.front().day == 20250301, "本月档最左是 1 日");
  CHECK(month.back().keys == 60, "本月档今天取到记录值");

  const std::vector<Point> year = build_series(s, Range::Year, 20250307);
  CHECK(year.size() == 3, "本年档 1 月到当前月各一点");
  CHECK(year[0].keys == 0, "1 月无数据补 0 点");
  CHECK(year[1].keys == 500, "2 月按自然月聚合");
  CHECK(year[2].keys == 100, "3 月聚合 40 + 60");
  CHECK(year[2].days_span == 7, "3 月的覆盖天数按已过天数（7 日）算");
  CHECK(year[1].days_span == 28, "2 月的覆盖天数是整月（2025 平年 28 天）");

  // 空 today：不生成任何点（调用方拿不到日期时不该画出一条假折线）。
  CHECK(build_series(s, Range::Week, 0).empty(), "today 非法时不生成序列");
  CHECK(build_series(s, Range::Today, 0).empty(), "today 非法时今日档同样不生成序列");
}

void test_series_today() {
  Store s;
  DayStat st;
  st.day = 20250307;
  st.keys = 208;
  st.hourly[9] = 120;   // 上午的一波
  st.hourly[14] = 88;   // 下午的一波
  upsert(s, st);

  const std::vector<Point> pts = build_series(s, Range::Today, 20250307);
  CHECK(pts.size() == 24, "今日档恒为 24 个点（0 时..23 时）");
  CHECK(pts.front().hour == 0 && pts.back().hour == 23, "点的 hour 依次是 0..23");
  CHECK(pts[9].keys == 120 && pts[14].keys == 88, "各小时点取对应小时计数");
  CHECK(pts[0].keys == 0 && pts[23].keys == 0, "没按键的小时（含未来小时）是 0 点");
  // 标签用纯数字（「N时」在 800px 绘图区下，倒数第二个刻度会与右缘钳制的 23 撞在一起）。
  CHECK(pts[9].label == "9", "小时标签是纯数字");
  CHECK(pts[0].label == "0" && pts[23].label == "23", "首尾小时标签");
  CHECK(pts[9].day == 20250307, "小时点的日期仍是今天");
  CHECK(pts[9].days_span == 1, "小时点也标 1 天（日均分母另按小时粒度整体算 1 天）");

  // 汇总语义（与日粒度不同）：总计 = 全天合计、日均 = 合计（只覆盖 1 天）、峰值 = 最大小时。
  const Summary sum = summarize(pts);
  CHECK(sum.total_keys == 208, "今日档区间总计 = 全天合计");
  CHECK(sum.daily_avg == 208, "今日档日均 = 合计（24 个小时点只覆盖 1 天）");
  CHECK(sum.peak_keys == 120, "今日档峰值 = 最大小时（不是最大天）");
  CHECK(sum.peak_label == "9", "峰值标签跟着峰值小时走");

  // 跨小时的数据要能分开落在各自的小时上（两个小时的合计 = 当日总数）。
  CHECK(pts[9].keys + pts[14].keys == st.keys, "跨小时数据合计与当日总数一致");

  // 无当日记录：仍画 24 个 0 点（X 轴宽度恒定，不随时间跳）。
  const std::vector<Point> empty = build_series(s, Range::Today, 20250308);
  CHECK(empty.size() == 24, "今日无记录时也画 24 个点");
  bool all_zero = true;
  for (const auto& pt : empty) {
    if (pt.keys != 0) all_zero = false;
  }
  CHECK(all_zero, "今日无记录时 24 点全 0");

  // 旧文件（今天那条没有 hourly）：小时序列回退全 0，点数照旧 24 个。
  Store legacy;
  DayStat only_keys;
  only_keys.day = 20250307;
  only_keys.keys = 300;  // 总数有，分布没有
  upsert(legacy, only_keys);
  const std::vector<Point> no_hour = build_series(legacy, Range::Today, 20250307);
  CHECK(no_hour.size() == 24, "缺 hourly 时仍画 24 个点");
  std::uint64_t sum_hours = 0;
  for (const auto& pt : no_hour) sum_hours += pt.keys;
  CHECK(sum_hours == 0, "缺 hourly 时小时序列全 0（不拿当日总数编分布）");
}

void test_summarize() {
  std::vector<Point> pts;
  Point p1;
  p1.day = 20250301;
  p1.label = "3/1";
  p1.keys = 100;
  pts.push_back(p1);
  Point p2;
  p2.day = 20250302;
  p2.label = "3/2";
  p2.keys = 0;
  pts.push_back(p2);
  Point p3;
  p3.day = 20250303;
  p3.label = "3/3";
  p3.keys = 50;
  pts.push_back(p3);

  const Summary sum = summarize(pts);
  CHECK(sum.total_keys == 150, "区间总计 = 各点之和");
  // 日均分母是「区间覆盖的自然天数」（3 天），不是「有数据的天数」（2 天）。
  // 用后者会算出 75 —— 刚装好的机器显示虚高日均就是这个错。
  CHECK(sum.daily_avg == 50, "日均分母是区间自然天数而不是有数据的天数");
  CHECK(sum.peak_keys == 100, "峰值取最大点");
  CHECK(sum.peak_label == "3/1", "峰值标签跟着峰值点走");

  CHECK(summarize({}).total_keys == 0, "空序列汇总为 0 不崩");
}

void test_series_month_days_span() {
  // 本年档：月粒度点的 days_span 决定日均分母，2024 闰年 2 月必须是 29。
  Store s;
  const std::vector<Point> year = build_series(s, Range::Year, 20240310);
  CHECK(year.size() == 3, "3 月 10 日 → 1/2/3 月三个点");
  CHECK(year[1].days_span == 29, "闰年 2 月的覆盖天数是 29");
  CHECK(year[2].days_span == 10, "当前月按已过天数算");
  const Summary sum = summarize(year);
  CHECK(sum.total_keys == 0 && sum.daily_avg == 0, "全 0 数据的日均是 0 不是除零");
}

void test_pixels_to_meters() {
  // 照搬 Tools3000 KeyStatsPage.tsx：mouseDistance * (0.0254 / 96)。
  const double one_inch_px = 96.0;
  CHECK(std::abs(pixels_to_meters(one_inch_px) - 0.0254) < 1e-9, "96 px = 1 英寸 = 0.0254 m");
  CHECK(std::abs(pixels_to_meters(9600.0) - 2.54) < 1e-9, "9600 px = 2.54 m");
  CHECK(pixels_to_meters(0.0) == 0.0, "0 px = 0 m");
  CHECK(pixels_to_meters(-5.0) == 0.0, "负值按 0 处理（不做负里程）");
}

void test_click_breakdown() {
  DayStat d;
  d.left_clicks = 10;
  d.right_clicks = 4;
  d.middle_clicks = 2;
  d.x1_clicks = 1;
  d.x2_clicks = 3;
  d.scrolls = 7;

  CHECK(d.clicks() == 20, "点击总数 = 五个按键之和，滚轮不计");
  const std::vector<ClickRow> rows = click_breakdown(d);
  CHECK(rows.size() == 6, "细分固定六行（左/右/中/侧键1/侧键2/滚轮）");
  CHECK(std::string(rows[0].label) == "左键" && rows[0].count == 10, "第一行是左键");
  CHECK(std::string(rows[2].label) == "中键" && rows[2].count == 2, "第三行是中键");
  CHECK(std::string(rows[3].label) == "侧键1" && rows[3].count == 1, "第四行是侧键1");
  CHECK(std::string(rows[4].label) == "侧键2" && rows[4].count == 3, "第五行是侧键2");
  CHECK(std::string(rows[5].label) == "滚轮" && rows[5].count == 7, "最后一行是滚轮");
  CHECK(!rows[5].is_click, "滚轮标为非点击（不参与占比）");
  CHECK(rows[0].is_click && rows[4].is_click, "五个按键行都计入点击总数");
}

void test_json_roundtrip() {
  Store s;
  DayStat d;
  d.day = 20250307;
  d.keys = 1234;
  d.left_clicks = 10;
  d.right_clicks = 4;
  d.middle_clicks = 2;
  d.x1_clicks = 1;
  d.x2_clicks = 3;
  d.scrolls = 7;
  d.mouse_px = 4200.5;
  d.hourly[0] = 5;
  d.hourly[9] = 120;
  d.hourly[23] = 7;
  upsert(s, d);
  s.today_keymap_day = 20250307;
  s.today_keymap[65] = 9;  // 'A'

  const Store back = from_json(to_json(s));
  CHECK(back.days.size() == 1, "往返后仍是一天");
  CHECK(back.days[0].day == 20250307, "日期往返不变");
  CHECK(back.days[0].keys == 1234, "按键数往返不变");
  CHECK(back.days[0].left_clicks == 10 && back.days[0].right_clicks == 4, "左右键往返不变");
  CHECK(back.days[0].middle_clicks == 2, "中键往返不变");
  CHECK(back.days[0].x1_clicks == 1 && back.days[0].x2_clicks == 3, "两个侧键往返不变");
  CHECK(back.days[0].scrolls == 7, "滚轮往返不变");
  CHECK(std::abs(back.days[0].mouse_px - 4200.5) < 1e-9, "轨迹像素往返不变");
  CHECK(back.days[0].hourly[0] == 5 && back.days[0].hourly[9] == 120 &&
            back.days[0].hourly[23] == 7,
        "分小时计数往返不变（含首尾小时）");
  CHECK(back.days[0].hourly[12] == 0, "没数据的小时往返仍是 0");
  CHECK(back.today_keymap_day == 20250307 && back.today_keymap[65] == 9, "今日 VK 分布往返不变");
  CHECK(total_keys(back) == 1234, "历史总按键数往返不变");

  // 老版本文件（只有左 / 右两列）：缺字段按 0，不能整条丢掉。
  nlohmann::json legacy = nlohmann::json::parse(
      R"({"schemaVersion":1,"days":[{"day":20250101,"keys":5,"leftClicks":3,"rightClicks":2,"mousePx":96}]})");
  const Store old = from_json(legacy);
  CHECK(old.days.size() == 1, "老文件照样读得进来");
  CHECK(old.days[0].middle_clicks == 0 && old.days[0].x2_clicks == 0, "缺字段按 0");
  CHECK(old.days[0].clicks() == 5, "老文件的点击总数不变");
  // 缺 hourly（3.43.0 及更早的文件）：按全 0，绝不整条丢掉或抛异常。
  bool hours_zero = true;
  for (const std::uint32_t h : old.days[0].hourly) {
    if (h != 0) hours_zero = false;
  }
  CHECK(hours_zero, "老文件缺 hourly → 24 个槽全 0");
  CHECK(old.days[0].keys == 5, "老文件的按键总数不受 hourly 缺失影响");
}

void test_json_bad_input() {
  // 坏值一律跳过或回退默认，绝不抛异常（恢复路径抛异常 = 程序起不来）。
  const Store not_obj = from_json(nlohmann::json::parse(R"([1,2,3])"));
  CHECK(not_obj.days.empty(), "根节点不是对象 → 空历史");

  const Store bad_days = from_json(nlohmann::json::parse(R"({"days":"oops"})"));
  CHECK(bad_days.days.empty(), "days 不是数组 → 空历史");

  const Store bad_day = from_json(nlohmann::json::parse(
      R"({"days":[{"day":20251301,"keys":1},{"day":20250101,"keys":2,"leftClicks":"x"}]})"));
  CHECK(bad_day.days.size() == 1, "非法日期整条跳过，坏字段按 0");
  CHECK(bad_day.days[0].day == 20250101, "留下的是那条合法日期");
  CHECK(bad_day.days[0].left_clicks == 0, "类型不符的字段按 0");

  // hourly 的坏值容忍：不是数组 → 全 0；短数组只填前面；非数字元素按 0。都不抛异常。
  const Store hourly_not_array = from_json(nlohmann::json::parse(
      R"({"days":[{"day":20250101,"keys":2,"hourly":"oops"}]})"));
  CHECK(hourly_not_array.days.size() == 1, "hourly 不是数组时当天条目仍保留");
  CHECK(hourly_not_array.days[0].hourly[0] == 0, "hourly 不是数组 → 全 0");

  const Store hourly_short = from_json(nlohmann::json::parse(
      R"({"days":[{"day":20250101,"keys":2,"hourly":[3,4]}]})"));
  CHECK(hourly_short.days[0].hourly[0] == 3 && hourly_short.days[0].hourly[1] == 4,
        "短数组按位填入已有的小时");
  CHECK(hourly_short.days[0].hourly[2] == 0 && hourly_short.days[0].hourly[23] == 0,
        "短数组没覆盖到的小时按 0");

  const Store hourly_bad_elem = from_json(nlohmann::json::parse(
      R"({"days":[{"day":20250101,"keys":2,"hourly":[1,"x",-5,2.9]}]})"));
  CHECK(hourly_bad_elem.days[0].hourly[0] == 1, "正常元素照常读入");
  CHECK(hourly_bad_elem.days[0].hourly[1] == 0, "非数字元素按 0");
  CHECK(hourly_bad_elem.days[0].hourly[2] == 0, "负数按 0（不做负计数）");
  CHECK(hourly_bad_elem.days[0].hourly[3] == 2, "浮点按整数部分读入");
}

void test_upsert_and_helpers() {
  Store s;
  DayStat b;
  b.day = 20250307;
  b.keys = 2;
  upsert(s, b);
  DayStat a;
  a.day = 20250301;
  a.keys = 1;
  upsert(s, a);
  CHECK(s.days.size() == 2 && s.days[0].day == 20250301, "upsert 保持按日期升序");

  DayStat b2 = b;
  b2.keys = 9;
  upsert(s, b2);
  CHECK(s.days.size() == 2, "同日 upsert 不新增条目");
  CHECK(find(s, 20250307) != nullptr && find(s, 20250307)->keys == 9, "同日 upsert 覆盖为新值");
  CHECK(total_keys(s) == 10, "历史总按键数是各日之和");

  s.today_keymap_day = 20250307;
  s.today_keymap[1] = 5;
  drop_keymap_unless(s, 20250307);
  CHECK(s.today_keymap[1] == 5, "同一天的 VK 分布保留");
  drop_keymap_unless(s, 20250308);
  CHECK(s.today_keymap[1] == 0 && s.today_keymap_day == 0, "跨天后丢掉昨天的 VK 分布");
}

void test_axis_and_format() {
  CHECK(nice_y_max(0.0) == 100.0, "全 0 数据给一个可读的默认上限");
  CHECK(nice_y_max(3712.0) == 4000.0, "上限取 4 等分的整洁数");
  CHECK(nice_y_max(400.0) == 400.0, "已是整洁数时不再放大");

  CHECK(format_count(0) == "0", "0 不加分隔符");
  CHECK(format_count(999) == "999", "三位数不加分隔符");
  CHECK(format_count(1000) == "1,000", "四位数加千分位");
  CHECK(format_count(1234567) == "1,234,567", "七位数加两个千分位");

  CHECK(format_axis(0.0) == "0", "Y 轴 0 就是 0");
  CHECK(format_axis(500.0) == "500", "小于 10 万直接显示");
  CHECK(format_axis(120000.0) == "120k", "十万以上缩写为 k");
  CHECK(format_axis(1000000.0) == "1M", "百万以上缩写为 M");

  const std::vector<int> ticks = x_tick_indices(30, 6);
  CHECK(!ticks.empty() && ticks.front() == 0 && ticks.back() == 29, "X 轴刻度保留首尾");
  CHECK(ticks.size() <= 6, "刻度数量不超过上限");
  CHECK(x_tick_indices(0, 6).empty(), "空序列不生成刻度");
  CHECK(x_tick_indices(1, 6).size() == 1, "单点只留一个刻度");
}

void test_range_index() {
  CHECK(range_from_index(0) == Range::Today, "0 → 今日");
  CHECK(range_from_index(1) == Range::Week, "1 → 近 7 天");
  CHECK(range_from_index(2) == Range::Month, "2 → 本月");
  CHECK(range_from_index(3) == Range::Year, "3 → 本年");
  CHECK(range_from_index(99) == Range::Week, "越界下标退近 7 天");
  CHECK(range_index(Range::Year) == 3, "range_index 与分段槽位同序");
}

// 悬浮提示的最近点选择（3.43.x）。
// 算错的表现只有悬停时才看得见：浮卡显示的是「光标旁边那一格」而不是光标下的点，
// 离屏截图连悬停都截不到，因此边界（空 / 单点 / 0 / 1 / 正中间）必须在这里钉死。
void test_nearest_point_index() {
  // 空序列：没有可悬停的点（页面据此不画浮卡，而不是去索引 pts[-1]）。
  CHECK(nearest_point_index(0, 0.5) == -1, "空序列返回 -1");
  CHECK(nearest_point_index(std::vector<Point>{}, 0.5) == -1, "空序列（vector 重载）返回 -1");

  // 单点：恒命中它自己（点少也不能让浮卡不弹）。
  CHECK(nearest_point_index(1, 0.0) == 0, "单点序列在左边界仍命中 0");
  CHECK(nearest_point_index(1, 0.5) == 0, "单点序列在中点命中 0");
  CHECK(nearest_point_index(1, 1.0) == 0, "单点序列在右边界命中 0");

  // 七点（近 7 天档的真实点数）：0 号贴左边界、6 号贴右边界，中间等距。
  CHECK(nearest_point_index(7, 0.0) == 0, "左边界命中首点");
  CHECK(nearest_point_index(7, 1.0) == 6, "右边界命中末点");
  CHECK(nearest_point_index(7, 0.5) == 3, "正中间命中中间点");
  CHECK(nearest_point_index(7, 0.2) == 1, "0.2 → 第 1 个点（每格 1/6）");
  CHECK(nearest_point_index(7, 0.8) == 5, "0.8 → 第 5 个点");
  // 相邻两点的正中（tie）取靠左那个：与 Tools3000 hoverIndex 的「严格小于才替换」
  // （先遇到的下标留下）同一口径。0.25 落在 1 号（1/6）与 2 号（2/6）的正中。
  CHECK(nearest_point_index(7, 0.25) == 1, "两点正中取靠左的点");
  CHECK(nearest_point_index(7, 0.75) == 4, "两点正中取靠左的点（右半段）");

  // 越界的相对位置：钳到首 / 末点，而不是返回 -1（浮卡不该在边缘突然消失）。
  CHECK(nearest_point_index(7, -0.4) == 0, "左越界钳到首点");
  CHECK(nearest_point_index(7, 1.4) == 6, "右越界钳到末点");
  CHECK(nearest_point_index(7, -1e9) == 0, "极端负值仍钳到首点");

  // 24 点（今日档）：一小时一格，逐个点扫一遍确认单调且不越界。
  bool monotonic = true;
  int prev = -1;
  for (int i = 0; i < 24; ++i) {
    const double rel = static_cast<double>(i) / 23.0;
    const int idx = nearest_point_index(24, rel);
    if (idx != i) monotonic = false;
    if (idx < prev) monotonic = false;
    prev = idx;
  }
  CHECK(monotonic, "24 点序列：每个点的自身相对位置都命中它自己");

  // 与 build_series 的序列配合：下标落在合法范围内（页面据此取 pts[idx]）。
  Store s;
  DayStat st;
  st.day = 20250307;
  st.keys = 100;
  st.hourly[14] = 100;
  upsert(s, st);
  const std::vector<Point> pts = build_series(s, Range::Today, 20250307);
  const int idx = nearest_point_index(pts, 14.0 / 23.0);
  CHECK(idx == 14 && pts[static_cast<std::size_t>(idx)].label == "14",
        "今日档 14 时的相对位置定位到标签「14」的点");
  CHECK(pts[static_cast<std::size_t>(idx)].keys == 100, "定位到的点带着该小时的按键数");
}

// 图表浮卡的落位与翻转（3.43.x）。算错的表现是「浮卡越出卡片被裁掉一半」或
// 「盖住卡片顶部的区间按钮」—— 同样只有悬停时才看得见。
void test_chart_tip_place() {
  // 安全区：绘图区内边界 (0,0)-(400,136)（= 真实绘图区的高度量级），浮卡 120×62。
  const float sl = 0.0f, st = 0.0f, sr = 400.0f, sb = 136.0f;
  const float tw = 120.0f, th = 62.0f;

  // 1) 绘图区中部的点：默认挂在数据点**上方** 8px、水平以点为中心。
  {
    const keyboard_heat::TipPoint pt = chart_tip_place(200.0f, 100.0f, tw, th, sl, st, sr, sb);
    CHECK(pt.y == 100.0f - 8.0f - th, "默认落在数据点上方 8px");
    CHECK(pt.x == 200.0f - tw * 0.5f, "水平以数据点为中心");
  }

  // 2) 靠顶的点：上方放不下 → 向下翻转到数据点下方（不越过安全区顶边）。
  {
    const keyboard_heat::TipPoint pt = chart_tip_place(200.0f, 20.0f, tw, th, sl, st, sr, sb);
    CHECK(pt.y == 20.0f + 8.0f, "顶部放不下时翻到数据点下方");
    CHECK(pt.y >= st && pt.y + th <= sb, "翻转后仍完整落在安全区内");
  }

  // 3) 最左 / 最右的点：水平钳制在安全区内（浮卡不越出卡片被裁掉）。
  {
    const keyboard_heat::TipPoint left = chart_tip_place(0.0f, 100.0f, tw, th, sl, st, sr, sb);
    CHECK(left.x >= sl, "最左侧点的浮卡不越左边界");
    const keyboard_heat::TipPoint right = chart_tip_place(400.0f, 100.0f, tw, th, sl, st, sr, sb);
    CHECK(right.x + tw <= sr, "最右侧点的浮卡不越右边界");
  }

  // 4) 上下都放不下（安全区比浮卡还矮）：仍被钳回安全区内，不跑到负坐标或越下边界。
  {
    const keyboard_heat::TipPoint pt = chart_tip_place(200.0f, 10.0f, tw, 200.0f, sl, st, sr, sb);
    CHECK(pt.y == st, "浮卡过高时贴顶而不是跑到负坐标");
  }

  // 5) 全盘扫描：任意位置、任意点（含贴着四边）浮卡都不越界。
  bool inside = true;
  for (float py = 0.0f; py <= 136.0f; py += 8.0f) {
    for (float px = 0.0f; px <= 400.0f; px += 25.0f) {
      const keyboard_heat::TipPoint pt = chart_tip_place(px, py, tw, th, sl, st, sr, sb);
      if (pt.x < sl || pt.x + tw > sr || pt.y < st || pt.y + th > sb) inside = false;
    }
  }
  CHECK(inside, "全盘扫描：浮卡恒落在安全区内");
}

// 占比分母（3.43.x）：四档统一用区间总计；今日档的 24 个小时点之和就是今天一天的按键数，
// 因此不特判、也不隐藏占比。分母为 0 时返回 0（页面据此不画占比行）。
void test_point_share_pct() {
  CHECK(std::fabs(point_share_pct(50, 200) - 25.0) < 1e-9, "占比 = 部分 / 总计");
  CHECK(point_share_pct(0, 200) == 0.0, "0 次占 0%");
  CHECK(point_share_pct(200, 200) == 100.0, "全部命中即 100%");
  CHECK(point_share_pct(50, 0) == 0.0, "总计为 0 时返回 0（不产生 NaN / inf）");
  CHECK(point_share_pct(0, 0) == 0.0, "0 / 0 也返回 0");

  // 今日档：分母是 24 个小时点之和（= 区间总计），小时占比之和应回到 100%。
  Store s;
  DayStat st;
  st.day = 20250307;
  st.hourly[9] = 120;
  st.hourly[14] = 88;
  st.keys = 208;
  upsert(s, st);
  const std::vector<Point> pts = build_series(s, Range::Today, 20250307);
  const Summary sum = summarize(pts);
  double total_pct = 0.0;
  for (const auto& pt : pts) total_pct += point_share_pct(pt.keys, sum.total_keys);
  CHECK(std::fabs(total_pct - 100.0) < 1e-9, "今日档各小时占比之和为 100%（分母 = 24 点合计）");
  CHECK(std::fabs(point_share_pct(pts[9].keys, sum.total_keys) - 120.0 * 100.0 / 208.0) < 1e-9,
        "今日档小时占比按全天合计算");
}

}  // namespace

int main() {
  test_date_arithmetic();
  test_series_week();
  test_series_month_and_year();
  test_summarize();
  test_series_month_days_span();
  test_pixels_to_meters();
  test_click_breakdown();
  test_json_roundtrip();
  test_json_bad_input();
  test_upsert_and_helpers();
  test_axis_and_format();
  test_range_index();
  test_series_today();
  test_nearest_point_index();
  test_chart_tip_place();
  test_point_share_pct();
  if (g_fail == 0) {
    std::printf("\nALL PASS\n");
    return 0;
  }
  std::printf("\n%d FAILED\n", g_fail);
  return 1;
}
