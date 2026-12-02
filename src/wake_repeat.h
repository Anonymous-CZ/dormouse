// 「唤醒定时器重复日程」的纯逻辑层（不 include <windows.h>，可由 test_wake_repeat 独立链接）。
//
// 背景：唤醒页原先只能布防**一次**（倒计时 / 定点）。3.9.6 起定点唤醒可选「每天 / 工作日」，
// 到点由客户端自动续排下一次。这里把三件事集中成一份可测逻辑：
//   1) 模式（once / daily / weekdays）及其 UI 展示名。「HH:MM」的解析/格式化不在这里 ——
//      已提到 src/clock_hm.h 作唯一真源（3.9.7 起原生 DTP 时间控件也要用同一份），
//      本头只保留同名薄转发；
//   2) next_due：由「模式 + 定点时刻 + 现在」算出**严格晚于现在**的下一次到点时刻；
//   3) should_rearm：一条重复日程「现在该不该续排」的判据（按条，见下）。
//
// 两条硬约束（错了都不会立刻暴露，但用户会实打实踩到）：
//   · next_due 必须**严格大于** from_ms：等于当前时刻算「已过」。否则 tick 会以同一个时刻
//     反复续排，闹钟永远停在「就是现在」而不触发（表现为「设了每天却再也不醒」）；
//   · 工作日必须按**本地墙钟逐日推进**判定星期，不能一次 +86400000 —— 夏令时切换那天不是
//     24 小时，固定加法会把整条日程向后推移一小时。
//
// 3.10.0 起重复日程**由每一条计划自己承载**（scheduler::Schedule::repeat /
// repeat_minute_of_day），本头不再有进程级「当前生效的重复日程」原子量：
//   · 那条全局单条语义正是「新建一个唤醒就把旧的顶掉」的根源，多定时器并存后它也无法表达
//     「两条链各自续排」；
//   · 置入的唯一入口是 scheduler::mark_wake_repeating()（在**布防成功之后**打在那一条上），
//     撤销 / 删除计划会把它清回 Once，于是「撤销后不会被自动布防回来」这条契约仍然成立。
//
// 3.14.0 起重复规则升级为结构化 Spec（模式 + 定点分钟 + 周几掩码 + 剩余次数）：
//   · Repeat 新增 Weekly：按用户勾选的周几掩码触发（bit0 = 周日 … bit6 = 周六）。掩码为空时
//     next_due 返回 nullopt —— 用户一个都没勾就不该排出日程，**不猜**一个默认星期；
//   · Spec::remaining 承载「限定次数」：0 = 不限，n>0 = 还会触发 n 次（含已布防未触发的
//     那一次）。「一次触发之后还有没有下一条」全部收口在 next_spec_after_fire，返回 nullopt
//     即链条结束。**不要**在 should_rearm 里判次数：最后一次照样要「响过再处理」，判据拆成
//     两处必然出现「最后一次布防被静默跳过」或「撤不掉的续排」这类不对称缺陷；
//   · 前瞻上界 8 天不变即可覆盖最坏情形（只勾某一天 → 需跨 7 天），循环必终止仍成立。
// 旧三参 next_due / should_rearm 保留薄重载，既有调用点与单测零改动。
#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include "clock_hm.h"

namespace wake_repeat {

// 重复方式。Once 是默认值，也是「配置文件被手改坏」时的回退值。
enum class Repeat {
  Once = 0,      // 一次性：只布防一次，不参与续排
  Daily = 1,     // 每天同一时刻
  Weekdays = 2,  // 工作日（周一至周五）同一时刻
  Weekly = 3,    // 每周若干个指定星期（由 Spec::weekdays 掩码决定）
};

// 周几掩码：bit0 = 周日 … bit6 = 周六（与 wake_repeat::weekday_of / Windows wDayOfWeek 同序）。
inline constexpr uint8_t kAllDaysMask = 0x7F;
inline constexpr uint8_t kWeekdaysMask = 0x3E;  // 周一~周五

// 掩码归一：清掉 bit7 及以上的越界位（手改配置 / 旧数据里可能出现）。
inline uint8_t normalize_weekdays(uint8_t mask) { return static_cast<uint8_t>(mask & 0x7F); }

// 周几短名（UI 勾选框与列表描述共用一份，避免两处文案漂移）。越界值按模 7 归一，不抛异常。
inline const char* weekday_label(int weekday) {
  static const char* kNames[] = {"日", "一", "二", "三", "四", "五", "六"};
  return kNames[(weekday % 7 + 7) % 7];
}

// 一条重复日程的完整描述。电源计划（scheduler）与软件计划（program_store）共用同一套语义，
// 新增字段一律加在这里，避免两条链路各自扩展后行为漂移。
struct Spec {
  Repeat mode = Repeat::Once;
  // repeat != Once 时的定点分钟数（HH*60+MM）。next_due 的唯一真源，与 UI 选择器无关。
  int minute_of_day = 0;
  // Weekly 生效：bit0 = 周日 … bit6 = 周六。Daily / Weekdays 忽略它（用 mask_of 的固定掩码）。
  uint8_t weekdays = 0;
  // 剩余触发次数：0 = 不限；n>0 = 还会触发 n 次（含已布防未触发的那一次）。
  int remaining = 0;
};

// 重复生效时的最长前瞻天数。每天模式最多看 1 天，工作日模式最多跨一个周末（3 天），
// 「每周只勾一天」最多跨 7 天；给到 8 天纯粹是「循环必终止」的硬上界，正常远早于它命中。
inline constexpr int kMaxLookaheadDays = 8;

inline constexpr int kMinutesPerDay = clock_hm::kMinutesPerDay;
inline constexpr int64_t kDayMs = 86400000;

inline bool is_repeating(Repeat r) { return r != Repeat::Once; }
inline bool is_repeating(const Spec& s) { return is_repeating(s.mode); }

// Spec 的有效掩码：Daily = 每天，Weekdays = 周一~周五，Weekly = 用户掩码，Once = 0（无日程）。
inline uint8_t mask_of(const Spec& s) {
  switch (s.mode) {
    case Repeat::Daily: return kAllDaysMask;
    case Repeat::Weekdays: return kWeekdaysMask;
    case Repeat::Weekly: return normalize_weekdays(s.weekdays);
    default: return 0;
  }
}

// 模式名（配置文件取值，camelCase 之外的既有风格：全小写单词）。
inline const char* to_str(Repeat r) {
  switch (r) {
    case Repeat::Daily: return "daily";
    case Repeat::Weekdays: return "weekdays";
    case Repeat::Weekly: return "weekly";
    default: return "once";
  }
}

// 由配置文件取值还原模式。无法识别（含空串、大小写不符、手改出的乱码）一律回退 fallback，
// 不抛异常 —— 与 wake_keepawake::normalize_minutes 同款容忍策略：读配置永远不能让程序崩。
// 3.14.0 新增 "weekly"；旧配置里不存在的取值行为逐字未变。
inline Repeat parse(const std::string& text, Repeat fallback = Repeat::Once) {
  if (text == "once") return Repeat::Once;
  if (text == "daily") return Repeat::Daily;
  if (text == "weekdays") return Repeat::Weekdays;
  if (text == "weekly") return Repeat::Weekly;
  return fallback;
}

// 分段选择器的索引 ↔ 模式（UI 只存 int，真值仍是 Repeat）。
inline int index_of(Repeat r) { return static_cast<int>(r); }

inline Repeat from_index(int index) {
  switch (index) {
    case static_cast<int>(Repeat::Daily): return Repeat::Daily;
    case static_cast<int>(Repeat::Weekdays): return Repeat::Weekdays;
    case static_cast<int>(Repeat::Weekly): return Repeat::Weekly;
    default: return Repeat::Once;
  }
}

// UI 展示名（分段选择器与状态条共用一份，避免两处文案漂移）。
inline const char* display_name(Repeat r) {
  switch (r) {
    case Repeat::Daily: return "每天";
    case Repeat::Weekdays: return "工作日";
    case Repeat::Weekly: return "每周";
    default: return "一次性";
  }
}

// 下面三个是「HH:MM ↔ 分钟数」的薄转发：实现（含容忍/严格策略的说明）在 src/clock_hm.h，
// 那里是唯一真源 —— 钟点输入框、钟点选择面板与命令层都要用同一份，各写一份必然漂移。
// 保留同名包装是为了既有调用点与 test_wake_repeat 零改动。
inline int normalize_minute_of_day(int minute) { return clock_hm::normalize_minute_of_day(minute); }

inline bool parse_hhmm(const std::string& text, int& minute_of_day) {
  return clock_hm::parse_hhmm(text, minute_of_day);
}

inline std::string format_hhmm(int minute_of_day) {
  return clock_hm::format_hhmm(minute_of_day);
}

// 人类可读的重复描述（计划中心列表 / 唤醒页状态条 / 软件计划行共用一份，避免文案漂移）：
//   「每天 08:00」「工作日 07:30」「每周 一三五 09:00 · 剩余 3 次」
// 一次性返回空串（调用方据此不画第二行）。掩码为空时写明「未选星期」，不要画成一条看不出
// 问题的日程 —— 那条计划实际永远不会触发。
inline std::string describe(const Spec& spec) {
  if (!is_repeating(spec)) return std::string();
  std::string text = display_name(spec.mode);
  if (spec.mode == Repeat::Weekly) {
    const uint8_t mask = normalize_weekdays(spec.weekdays);
    text += " ";
    bool any = false;
    for (int wd = 0; wd < 7; ++wd) {  // 从周日起遍历，与掩码位序一致
      if ((mask & (1u << wd)) == 0) continue;
      text += weekday_label(wd);
      any = true;
    }
    if (!any) text += "（未选星期）";
  }
  text += " " + format_hhmm(spec.minute_of_day);
  if (spec.remaining > 0) text += " · 剩余 " + std::to_string(spec.remaining) + " 次";
  return text;
}

namespace detail {

// 向下取整除法（epoch 毫秒可能被手改配置写成负数，C++ 的 / 是向零截断，直接用会算错星期）。
inline int64_t floor_div(int64_t a, int64_t b) {
  const int64_t q = a / b;
  return (a % b != 0 && ((a < 0) != (b < 0))) ? q - 1 : q;
}

}  // namespace detail

// 本地墙钟星期：0 = 周日 … 6 = 周六。
// 由「本地 epoch 天数」直接推出，不走公历换算：1970-01-01 是周四（= 4）。
inline int weekday_of(int64_t epoch_ms, int64_t offset_ms) {
  const int64_t days = detail::floor_div(epoch_ms + offset_ms, kDayMs);
  return static_cast<int>(((days % 7) + 7 + 4) % 7);
}

// 下一次到点时刻（严格晚于 from_ms）；Once、Weekly 掩码为空、或不可能命中时返回 nullopt。
//
// 逐日推进而不是「算今天该时刻，过了就 +86400000」：后者在夏令时切换那天会把时刻整体
// 推移一小时（那天只有 23 或 25 小时）。这里每天都用「本地日序号 → 当天墙钟时刻 → epoch」
// 重新换算，与 timeutil::wall_to_epoch_ms 同一套口径（本头刻意不 include 它，只对齐算法，
// 好处是这一层能被单测独立链接；一次性模式仍走 timeutil::resolve_at，行为一字未改）。
//
// 星期判定统一走 mask_of：工作日过去用「wd == 0 || wd == 6 就 continue」，现在改成掩码，
// 三种模式共用一条判定路径 —— 否则「每周指定星期」会变成第三份看起来一样的循环。
inline std::optional<int64_t> next_due(const Spec& spec, int64_t from_ms, int64_t offset_ms) {
  if (!is_repeating(spec)) return std::nullopt;
  const uint8_t mask = mask_of(spec);
  if (mask == 0) return std::nullopt;  // Weekly 没勾任何星期：不给日程，不猜默认值
  const int minute = normalize_minute_of_day(spec.minute_of_day);
  const int64_t day_index = detail::floor_div(from_ms + offset_ms, kDayMs);
  for (int step = 0; step < kMaxLookaheadDays; ++step) {
    const int64_t day = day_index + step;
    const int wd = static_cast<int>(((day % 7) + 7 + 4) % 7);
    if ((mask & (1u << wd)) == 0) continue;  // 这天不在日程上：顺延到下一天
    const int64_t due = day * kDayMs + static_cast<int64_t>(minute) * 60000 - offset_ms;
    if (due > from_ms) return due;
  }
  return std::nullopt;
}

// 旧三参重载（唤醒页与既有调用点 / 单测）：语义与 3.13.0 逐字一致。
// Weekly 不在旧枚举语义里，这里按「工作日掩码」兜底（旧调用点不会传 Weekly；这样写只是
// 不让新枚举值悄悄落进 Once 分支，变成一个「设了却不响」的静默失败）。
inline std::optional<int64_t> next_due(Repeat r, int minute_of_day, int64_t from_ms,
                                       int64_t offset_ms) {
  Spec spec;
  spec.mode = r;
  spec.minute_of_day = minute_of_day;
  spec.weekdays = kWeekdaysMask;
  return next_due(spec, from_ms, offset_ms);
}

// 一次触发之后的下一条日程；nullopt = 这条链到此结束（一次性，或剩余次数刚好用尽）。
// 这是「限定次数」的唯一判据：调用方（唤醒续排 / 休眠续排 / 软件计划推进）只按空与非空
// 分派，不再各自数次数 —— 数次数的地方一旦分散，撤销 / 恢复 / 远程改计划三条路径就会各错一种。
inline std::optional<Spec> next_spec_after_fire(const Spec& fired) {
  if (!is_repeating(fired)) return std::nullopt;
  if (fired.remaining <= 0) return fired;         // 0（或负数）= 不限：原样续排
  if (fired.remaining == 1) return std::nullopt;  // 最后一次已经用完
  Spec next = fired;
  next.remaining = fired.remaining - 1;
  return next;
}

// ───────────────────────── 续排判据（按条） ─────────────────────────

// 一条重复日程「现在该不该续排」：重复生效（mode != Once），且「当前没有布防的定时器」或
// 「已布防的那个确实响过」。
//
// 两个分支各有明确用途，缺一不可：
//   · 没有布防的定时器 → 启动恢复 / 重试：进程重启后计划里的日程必须立刻接上
//     （否则「每天 07:30」在下次开机后静默失效），上一次续排失败也要能继续重试；
//   · 已布防且已响过 → 正常到点续排。
// 必须排除的第三种状态是「已布防、但闹钟还没响」：那时续排会把用户刚设的时刻往后推一整个
// 周期（表现为「刚点完布防，剩余时间就多了一天」）。timer_present 为真时 fired 才有意义。
//
// 3.14.0：本判据**不看剩余次数**。次数用尽的最后一条同样要「响过再处理」，只是处理时
// next_spec_after_fire 返回空 → 走终止链；把次数判据塞进来会让最后一次要么被静默跳过
// （留一条永远不响的计划）要么被反复续排（撤不掉）。
inline bool should_rearm(const Spec& spec, bool timer_present, bool fired) {
  return is_repeating(spec) && (!timer_present || fired);
}

// 旧一参重载（唤醒页与既有单测）。
inline bool should_rearm(Repeat mode, bool timer_present, bool fired) {
  Spec spec;
  spec.mode = mode;
  return should_rearm(spec, timer_present, fired);
}

}  // namespace wake_repeat
