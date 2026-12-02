// 单元测试：唤醒定时器重复日程的纯逻辑（src/wake_repeat.h）。
//
// 覆盖点（每一条都是「跑一次看起来正常、过一天/换台机器/手改配置就失效」的契约）：
//   - next_due 严格晚于 from_ms：正好等于当前时刻算「已过」，否则 tick 会以同一时刻反复
//     续排，闹钟卡在「就是现在」永不触发（表现为「设了每天却再也不醒」）；
//   - 每天：今天该时刻未到取今天，已过（或正好等于）取明天；
//   - 工作日：周五该时刻已过 → 下周一；周六/周日一律顺延到周一；工作日当天未到不推迟；
//   - 逐日推进用**本地墙钟**日序号判定星期：同一个 UTC 时刻在 UTC+8 / UTC-6 下属于不同的
//     本地日期（固定 +86400000 的写法在夏令时切换那天就会错一小时）；
//   - 续排判据（按条）：重复生效 +（没有布防的定时器 或 闹钟确实响过）。
//     少了「闹钟确实响过」这一条，会在刚布防时立刻把用户设的时刻推到下一个周期；
//   - 模式 / 展示名 / 定点时刻的解析在非法取值下一律回退一次性，不抛异常。
// 3.10.0 起本头**没有**进程级生效态了（重复日程记在每条计划上，见 scheduler.h），
// 因此「生效态成对可见」「置为一次性等价清空」那组断言随之删除，改由 test_scheduler_repeat
// 的按条续排 / 撤销语义覆盖。
// 3.14.0 起重复规则升级为结构化 Spec（模式 + 定点分钟 + 周几掩码 + 剩余次数）：
//   - Weekly：按用户勾选的周几掩码触发，掩码为空时**不给日程**（返回空），不猜一个默认值；
//   - remaining：0 = 不限，n>0 = 还会触发 n 次（含已布防未触发的那次）。
//     「一次触发之后还有没有下一条」全部收口在 next_spec_after_fire：返回空即链条结束，
//     调用方（唤醒布防 / 休眠续排 / 软件计划）只需按空/非空分派，不再各自数次数。
#include <cstdint>
#include <cstdio>
#include <string>

#include "wake_repeat.h"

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

using wake_repeat::Repeat;

constexpr int64_t kDay = wake_repeat::kDayMs;

// 本地墙钟「epoch 日序号 + HH:MM」→ epoch 毫秒（测试侧自己算期望值，不走生产代码的循环）。
int64_t at(int64_t day_index, int hour, int minute, int64_t offset_ms) {
  return day_index * kDay + (hour * 60 + minute) * 60000 - offset_ms;
}

// 1970-01-01 是周四；下表把「epoch 日序号 → 星期」写死成可读常量，避免测试自己发明历法。
constexpr int64_t kThu0 = 0;   // 1970-01-01 周四
constexpr int64_t kFri1 = 1;   // 1970-01-02 周五
constexpr int64_t kSat2 = 2;   // 1970-01-03 周六
constexpr int64_t kSun3 = 3;   // 1970-01-04 周日
constexpr int64_t kMon4 = 4;   // 1970-01-05 周一
constexpr int64_t kWed6 = 6;   // 1970-01-07 周三
constexpr int64_t kFri8 = 8;   // 1970-01-09 周五
constexpr int64_t kSun10 = 10; // 1970-01-11 周日

void test_mode_roundtrip() {
  CHECK(wake_repeat::to_str(Repeat::Once) == std::string("once"), "Once 序列化为 once");
  CHECK(wake_repeat::to_str(Repeat::Daily) == std::string("daily"), "Daily 序列化为 daily");
  CHECK(wake_repeat::to_str(Repeat::Weekdays) == std::string("weekdays"),
        "Weekdays 序列化为 weekdays");
  CHECK(wake_repeat::to_str(Repeat::Weekly) == std::string("weekly"),
        "Weekly 序列化为 weekly（3.14.0 新增）");
  CHECK(wake_repeat::parse("once") == Repeat::Once, "解析 once");
  CHECK(wake_repeat::parse("daily") == Repeat::Daily, "解析 daily");
  CHECK(wake_repeat::parse("weekdays") == Repeat::Weekdays, "解析 weekdays");
  CHECK(wake_repeat::parse("weekly") == Repeat::Weekly, "解析 weekly");
  CHECK(wake_repeat::parse("") == Repeat::Once, "空串回退一次性");
  CHECK(wake_repeat::parse("DAILY") == Repeat::Once, "大小写不符回退一次性");
  CHECK(wake_repeat::parse("everyday", Repeat::Weekdays) == Repeat::Weekdays,
        "非法值回退到调用方给的 fallback");
  CHECK(wake_repeat::index_of(Repeat::Weekdays) == 2, "Weekdays 的 UI 索引为 2");
  CHECK(wake_repeat::index_of(Repeat::Weekly) == 3, "Weekly 的 UI 索引为 3");
  CHECK(wake_repeat::from_index(1) == Repeat::Daily, "索引 1 → Daily");
  CHECK(wake_repeat::from_index(3) == Repeat::Weekly, "索引 3 → Weekly");
  CHECK(wake_repeat::from_index(99) == Repeat::Once, "越界索引回退一次性");
  CHECK(!wake_repeat::is_repeating(Repeat::Once), "一次性不属于重复");
  CHECK(wake_repeat::is_repeating(Repeat::Daily), "每天属于重复");
  CHECK(wake_repeat::is_repeating(Repeat::Weekdays), "工作日属于重复");
  CHECK(wake_repeat::is_repeating(Repeat::Weekly), "每周（指定星期）属于重复");
  CHECK(std::string(wake_repeat::display_name(Repeat::Daily)) == std::string("每天"),
        "展示名：每天");
  CHECK(std::string(wake_repeat::display_name(Repeat::Weekdays)) == std::string("工作日"),
        "展示名：工作日");
  CHECK(std::string(wake_repeat::display_name(Repeat::Weekly)) == std::string("每周"),
        "展示名：每周");
  // 掩码常量：工作日 = 周一~周五（bit1..bit5）
  CHECK(wake_repeat::kWeekdaysMask == 0x3E, "工作日掩码 = 0x3E（周一~周五）");
  CHECK(wake_repeat::kAllDaysMask == 0x7F, "每天掩码 = 0x7F");
  CHECK(wake_repeat::normalize_weekdays(0xFF) == 0x7F, "掩码归一：高位越界位清零");
}

void test_parse_hhmm() {
  int m = -1;
  CHECK(wake_repeat::parse_hhmm("07:30", m) && m == 7 * 60 + 30, "解析 07:30");
  CHECK(wake_repeat::parse_hhmm("00:00", m) && m == 0, "解析 00:00");
  CHECK(wake_repeat::parse_hhmm("23:59", m) && m == 23 * 60 + 59, "解析 23:59");
  CHECK(wake_repeat::parse_hhmm(" 7:5 ", m) && m == 7 * 60 + 5, "容忍首尾空白与个位小时/分钟");
  CHECK(!wake_repeat::parse_hhmm("24:00", m), "24 点拒绝");
  CHECK(!wake_repeat::parse_hhmm("07:60", m), "60 分拒绝");
  CHECK(!wake_repeat::parse_hhmm("0730", m), "缺冒号拒绝");
  CHECK(!wake_repeat::parse_hhmm(":30", m), "小时段为空拒绝");
  CHECK(!wake_repeat::parse_hhmm("07:", m), "分钟段为空拒绝");
  CHECK(!wake_repeat::parse_hhmm("07:30:00", m), "带秒拒绝（唤醒粒度就是分钟）");
  CHECK(!wake_repeat::parse_hhmm("", m), "空串拒绝");
  CHECK(!wake_repeat::parse_hhmm("abc", m), "非数字拒绝（不得抛异常）");
  CHECK(!wake_repeat::parse_hhmm("9999999999:00", m), "超长数字拒绝（不得抛异常）");
}

void test_format_hhmm() {
  CHECK(wake_repeat::format_hhmm(0) == std::string("00:00"), "格式化 00:00");
  CHECK(wake_repeat::format_hhmm(7 * 60 + 30) == std::string("07:30"), "格式化 07:30");
  CHECK(wake_repeat::format_hhmm(23 * 60 + 59) == std::string("23:59"), "格式化 23:59");
  CHECK(wake_repeat::format_hhmm(-5) == std::string("00:00"), "负数钳到 00:00");
  CHECK(wake_repeat::format_hhmm(99999) == std::string("23:59"), "超范围钳到 23:59");
  int m = 0;
  CHECK(wake_repeat::parse_hhmm(wake_repeat::format_hhmm(13 * 60 + 7), m) && m == 13 * 60 + 7,
        "格式化后再解析回原值");
}

void test_next_due_once() {
  CHECK(!wake_repeat::next_due(Repeat::Once, 8 * 60, at(kWed6, 0, 0, 0), 0).has_value(),
        "一次性模式不参与续排（next_due 返回空）");
}

void test_next_due_daily() {
  const int64_t offset = 0;
  const int minute = 8 * 60;
  // 周三 06:00 布防「每天 08:00」→ 就是今天 08:00。
  auto d1 = wake_repeat::next_due(Repeat::Daily, minute, at(kWed6, 6, 0, offset), offset);
  CHECK(d1.has_value() && *d1 == at(kWed6, 8, 0, offset), "每天：今天该时刻未到取今天");
  // 周三 12:00 → 明天 08:00。
  auto d2 = wake_repeat::next_due(Repeat::Daily, minute, at(kWed6, 12, 0, offset), offset);
  CHECK(d2.has_value() && *d2 == at(kWed6 + 1, 8, 0, offset), "每天：已过取明天");
  // 正好等于当前时刻 → 视为已过，取明天（严格未来是硬契约）。
  auto d3 = wake_repeat::next_due(Repeat::Daily, minute, at(kWed6, 8, 0, offset), offset);
  CHECK(d3.has_value() && *d3 == at(kWed6 + 1, 8, 0, offset), "每天：正好等于当前时刻取明天");
  CHECK(d3.has_value() && *d3 > at(kWed6, 8, 0, offset), "每天：结果严格晚于 from");
}

void test_next_due_weekdays() {
  const int64_t offset = 0;
  const int minute = 8 * 60;
  // 周三 06:00 → 当天 08:00（工作日且未到，不推迟）。
  auto w1 = wake_repeat::next_due(Repeat::Weekdays, minute, at(kWed6, 6, 0, offset), offset);
  CHECK(w1.has_value() && *w1 == at(kWed6, 8, 0, offset), "工作日：周三未到取当天");
  // 周三 12:00 → 周四 08:00。
  auto w2 = wake_repeat::next_due(Repeat::Weekdays, minute, at(kWed6, 12, 0, offset), offset);
  CHECK(w2.has_value() && *w2 == at(kWed6 + 1, 8, 0, offset), "工作日：周三已过取周四");
  // 周五 12:00 → 下周一 08:00（跳过周六周日）。
  auto w3 = wake_repeat::next_due(Repeat::Weekdays, minute, at(kFri8, 12, 0, offset), offset);
  CHECK(w3.has_value() && *w3 == at(kMon4 + 7, 8, 0, offset), "工作日：周五已过顺延到下周一");
  // 周六 → 下周一。
  auto w4 = wake_repeat::next_due(Repeat::Weekdays, minute, at(kSat2, 9, 0, offset), offset);
  CHECK(w4.has_value() && *w4 == at(kMon4, 8, 0, offset), "工作日：周六顺延到下周一");
  // 周日 23:00 → 次日（周一）08:00。
  auto w5 = wake_repeat::next_due(Repeat::Weekdays, minute, at(kSun10, 23, 0, offset), offset);
  CHECK(w5.has_value() && *w5 == at(kSun10 + 1, 8, 0, offset), "工作日：周日顺延到下周一");
  CHECK(wake_repeat::weekday_of(at(kSun10, 12, 0, offset), offset) == 0, "周日星期号为 0");
  CHECK(wake_repeat::weekday_of(at(kSat2, 12, 0, offset), offset) == 6, "周六星期号为 6");
  CHECK(wake_repeat::weekday_of(at(kThu0, 12, 0, offset), offset) == 4, "1970-01-01 是周四");
}

// 时区口径：同一个 UTC 时刻在 UTC+8 与 UTC-6 下属于不同的本地日期，星期与到点都要跟着变。
void test_next_due_timezone() {
  const int64_t plus8 = 8 * 3600000;
  const int64_t minus6 = -6 * 3600000;
  const int minute = 8 * 60;
  // UTC+8 下「1970-01-07 09:00 本地」= 周三 09:00，已过 08:00 → 周四 08:00 本地。
  const int64_t from_plus8 = at(kWed6, 9, 0, plus8);
  CHECK(wake_repeat::weekday_of(from_plus8, plus8) == 3, "UTC+8 下该时刻是周三");
  auto p = wake_repeat::next_due(Repeat::Daily, minute, from_plus8, plus8);
  CHECK(p.has_value() && *p == at(kWed6 + 1, 8, 0, plus8), "UTC+8：每天 08:00 取本地次日");

  // UTC-6 下「1970-01-07 09:00 本地」= UTC 01-07 15:00（仍是周三）→ 次日本地 08:00。
  const int64_t from_minus6 = at(kWed6, 9, 0, minus6);
  CHECK(wake_repeat::weekday_of(from_minus6, minus6) == 3, "UTC-6 下该时刻仍是周三");
  auto q = wake_repeat::next_due(Repeat::Daily, minute, from_minus6, minus6);
  CHECK(q.has_value() && *q == at(kWed6 + 1, 8, 0, minus6), "UTC-6：每天 08:00 取本地次日");

  // 本地日期不同的关键用例：UTC 周五 23:30 在 UTC+8 下已经是周六 07:30。
  const int64_t late_friday = at(kFri8, 23, 30, 0);
  CHECK(wake_repeat::weekday_of(late_friday, 0) == 5, "UTC 下是周五");
  CHECK(wake_repeat::weekday_of(late_friday, plus8) == 6, "UTC+8 下已是周六");
  auto sat = wake_repeat::next_due(Repeat::Weekdays, minute, late_friday, plus8);
  CHECK(sat.has_value() && wake_repeat::weekday_of(*sat, plus8) == 1,
        "工作日：UTC+8 下周六布防顺延到周一（按本地墙钟判星期）");
}

// 3.14.0：Weekly 按用户勾选的周几掩码触发（bit0=周日 … bit6=周六）。
void test_next_due_weekly() {
  const int64_t offset = 0;
  const int minute = 8 * 60;
  const uint8_t mwf = 0x2A;  // 周一 | 周三 | 周五
  auto v1 = wake_repeat::next_due(wake_repeat::Spec{Repeat::Weekly, minute, mwf, 0},
                                  at(kWed6, 6, 0, offset), offset);
  CHECK(v1.has_value() && *v1 == at(kWed6, 8, 0, offset), "每周(一三五)：周三未到取当天");
  auto v2 = wake_repeat::next_due(wake_repeat::Spec{Repeat::Weekly, minute, mwf, 0},
                                  at(kWed6, 12, 0, offset), offset);
  CHECK(v2.has_value() && *v2 == at(kFri8, 8, 0, offset), "每周(一三五)：周三已过跳到周五");
  auto v3 = wake_repeat::next_due(wake_repeat::Spec{Repeat::Weekly, minute, mwf, 0},
                                  at(kFri8, 12, 0, offset), offset);
  CHECK(v3.has_value() && *v3 == at(kMon4 + 7, 8, 0, offset),
        "每周(一三五)：周五已过跨周末到下周一（前瞻要够 7 天）");
  auto v4 = wake_repeat::next_due(wake_repeat::Spec{Repeat::Weekly, minute, mwf, 0},
                                  at(kSat2, 9, 0, offset), offset);
  CHECK(v4.has_value() && *v4 == at(kMon4, 8, 0, offset), "每周：周六布防取下一个周一");
  // 只勾周日：跨 4 天仍要命中（前瞻上界不是「工作日那种 3 天」）。
  auto v5 = wake_repeat::next_due(wake_repeat::Spec{Repeat::Weekly, minute, 0x01, 0},
                                  at(kWed6, 6, 0, offset), offset);
  CHECK(v5.has_value() && *v5 == at(kSun10, 8, 0, offset), "每周(仅周日)：跨 4 天命中周日");
  // 掩码为空：不给日程（不猜默认值），否则会排出一条用户没选过的星期。
  CHECK(!wake_repeat::next_due(wake_repeat::Spec{Repeat::Weekly, minute, 0, 0},
                               at(kWed6, 6, 0, offset), offset)
             .has_value(),
        "每周：掩码为空返回空（不猜默认星期）");
  // 高位越界位不得影响判定（手改配置 / 旧数据里可能出现）。
  auto v6 = wake_repeat::next_due(wake_repeat::Spec{Repeat::Weekly, minute, 0x01 | 0x80, 0},
                                  at(kWed6, 6, 0, offset), offset);
  CHECK(v6.has_value() && *v6 == at(kSun10, 8, 0, offset), "每周：高位越界位被忽略");
}

// Spec：模式 + 定点分钟 + 周几掩码 + 剩余次数。次数只影响「触发之后还有没有下一条」，
// 不参与 next_due（多一次少一次都要算同一个到点时刻）。
void test_spec_next_due() {
  const int64_t offset = 0;
  const int minute = 8 * 60;
  const auto from = at(kWed6, 12, 0, offset);
  auto d = wake_repeat::next_due(wake_repeat::Spec{Repeat::Daily, minute, wake_repeat::kAllDaysMask, 0},
                                 from, offset);
  auto d_ref = wake_repeat::next_due(Repeat::Daily, minute, from, offset);
  CHECK(d.has_value() && d_ref.has_value() && *d == *d_ref,
        "Spec 与旧三参重载对每天给出同一到点");
  auto w = wake_repeat::next_due(
      wake_repeat::Spec{Repeat::Weekdays, minute, wake_repeat::kWeekdaysMask, 0}, from, offset);
  auto w_ref = wake_repeat::next_due(Repeat::Weekdays, minute, from, offset);
  CHECK(w.has_value() && w_ref.has_value() && *w == *w_ref,
        "Spec 与旧三参重载对工作日给出同一到点");
  auto limited = wake_repeat::next_due(
      wake_repeat::Spec{Repeat::Daily, minute, wake_repeat::kAllDaysMask, 1}, from, offset);
  CHECK(limited.has_value() && *limited == *d, "剩余次数为 1 时 next_due 不变（最后一次照常到点）");
  CHECK(!wake_repeat::next_due(wake_repeat::Spec{Repeat::Once, minute, 0, 0}, from, offset)
             .has_value(),
        "一次性 Spec 不给日程");
  CHECK(wake_repeat::is_repeating(wake_repeat::Spec{Repeat::Weekly, minute, 0x2A, 0}),
        "Spec 版 is_repeating：Weekly 生效");
  CHECK(!wake_repeat::is_repeating(wake_repeat::Spec{Repeat::Once, minute, 0, 3}),
        "Spec 版 is_repeating：一次性即使带次数也不续排");
}

// 「一次触发之后的下一条日程」：nullopt = 这条链到此结束。这是「限定次数」的唯一判据。
void test_next_spec_after_fire() {
  const int minute = 8 * 60;
  CHECK(!wake_repeat::next_spec_after_fire(wake_repeat::Spec{Repeat::Once, minute, 0, 0})
             .has_value(),
        "一次性触发后没有下一条");
  auto unlimited =
      wake_repeat::next_spec_after_fire(wake_repeat::Spec{Repeat::Daily, minute, 0x7F, 0});
  CHECK(unlimited.has_value() && unlimited->mode == Repeat::Daily &&
            unlimited->minute_of_day == minute && unlimited->remaining == 0,
        "不限次数：原样返回同一条日程");
  auto third = wake_repeat::next_spec_after_fire(wake_repeat::Spec{Repeat::Daily, minute, 0x7F, 3});
  CHECK(third.has_value() && third->remaining == 2, "剩余 3 次触发后剩 2 次");
  CHECK(!wake_repeat::next_spec_after_fire(wake_repeat::Spec{Repeat::Daily, minute, 0x7F, 1})
             .has_value(),
        "剩余 1 次触发后链条结束（不再排下一条）");
  auto weekly = wake_repeat::next_spec_after_fire(wake_repeat::Spec{Repeat::Weekly, minute, 0x2A, 5});
  CHECK(weekly.has_value() && weekly->mode == Repeat::Weekly && weekly->weekdays == 0x2A &&
            weekly->remaining == 4,
        "每周：续排保留周几掩码并递减次数");
  auto wd = wake_repeat::next_spec_after_fire(
      wake_repeat::Spec{Repeat::Weekdays, minute, wake_repeat::kWeekdaysMask, 2});
  CHECK(wd.has_value() && wd->mode == Repeat::Weekdays && wd->remaining == 1,
        "工作日：同样按次数递减");
}

// 列表 / 状态条共用的人类可读描述：计划中心、唤醒页、软件计划行都取这一份，避免文案漂移。
void test_describe() {
  CHECK(wake_repeat::describe(wake_repeat::Spec{Repeat::Once, 8 * 60, 0, 0}).empty(),
        "一次性描述为空串（调用方据此不画第二行）");
  CHECK(wake_repeat::describe(wake_repeat::Spec{Repeat::Daily, 8 * 60, 0x7F, 0}) ==
            std::string("每天 08:00"),
        "每天描述");
  CHECK(wake_repeat::describe(wake_repeat::Spec{Repeat::Weekdays, 7 * 60 + 30, 0x3E, 0}) ==
            std::string("工作日 07:30"),
        "工作日描述");
  CHECK(wake_repeat::describe(wake_repeat::Spec{Repeat::Weekly, 9 * 60, 0x2A, 0}) ==
            std::string("每周 一三五 09:00"),
        "每周描述：星期按掩码位序（日→六）拼接");
  CHECK(wake_repeat::describe(wake_repeat::Spec{Repeat::Daily, 8 * 60, 0x7F, 3}) ==
            std::string("每天 08:00 · 剩余 3 次"),
        "限定次数写进描述，列表里一眼可见");
  CHECK(wake_repeat::describe(wake_repeat::Spec{Repeat::Weekly, 8 * 60, 0, 0}) ==
            std::string("每周 （未选星期） 08:00"),
        "每周未选星期时写明，不画成一条看不出问题的日程");
}

// 续排判据（按条）：3.10.0 起重复日程由每条计划自己承载，判据也只看这一条 ——
// timer_present = 这一条当前有没有布防的定时器，fired = 那个定时器是否确实响过。
// 3.14.0 起次数不在这里判：最后一次照样要「响过再处理」，有没有下一条由
// next_spec_after_fire 决定（见 test_next_spec_after_fire）。
void test_should_rearm_spec() {
  CHECK(wake_repeat::should_rearm(
            wake_repeat::Spec{Repeat::Daily, 8 * 60, wake_repeat::kAllDaysMask, 0}, true, true),
        "Spec：重复 + 已布防 + 响过 → 续排");
  CHECK(!wake_repeat::should_rearm(
            wake_repeat::Spec{Repeat::Daily, 8 * 60, wake_repeat::kAllDaysMask, 0}, true, false),
        "Spec：已布防未响不续排");
  CHECK(wake_repeat::should_rearm(
            wake_repeat::Spec{Repeat::Weekly, 8 * 60, 0x2A, 1}, false, false),
        "Spec：最后一条且无布防时仍要接上（启动恢复）");
  CHECK(!wake_repeat::should_rearm(wake_repeat::Spec{Repeat::Once, 8 * 60, 0, 0}, true, true),
        "Spec：一次性不续排");
}

void test_should_rearm() {
  CHECK(wake_repeat::should_rearm(Repeat::Daily, true, true), "重复 + 已布防 + 闹钟响过 → 续排");
  CHECK(!wake_repeat::should_rearm(Repeat::Daily, true, false),
        "已布防但闹钟未响不续排（否则刚布防就把时刻推到下一个周期）");
  CHECK(wake_repeat::should_rearm(Repeat::Daily, false, false),
        "没有布防的定时器要接上（启动恢复 / 上次布防失败后重试）");
  CHECK(wake_repeat::should_rearm(Repeat::Daily, false, true),
        "没有布防时 fired 不参与判定（保持「无布防就补一次」这一条）");
  CHECK(wake_repeat::should_rearm(Repeat::Weekdays, true, true), "工作日同样按此判据续排");
  CHECK(!wake_repeat::should_rearm(Repeat::Once, true, true), "一次性不续排（有布防）");
  CHECK(!wake_repeat::should_rearm(Repeat::Once, false, false), "一次性不续排（无布防）");
}

}  // namespace

int main() {
  test_mode_roundtrip();
  test_parse_hhmm();
  test_format_hhmm();
  test_next_due_once();
  test_next_due_daily();
  test_next_due_weekdays();
  test_next_due_timezone();
  test_next_due_weekly();
  test_spec_next_due();
  test_next_spec_after_fire();
  test_describe();
  test_should_rearm_spec();
  test_should_rearm();
  if (g_fail == 0) {
    std::printf("\n全部唤醒重复日程测试通过\n");
    return 0;
  }
  std::printf("\n%d 项唤醒重复日程测试失败\n", g_fail);
  return 1;
}
