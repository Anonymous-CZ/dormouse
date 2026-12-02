// 单元测试：定时亮度计划的纯逻辑（JSON 往返 / 下一次到点 / 触发记账 / 剪枝 / 坏值容错）。
//
// 为什么需要它：这份文件是**运行数据**，用户不会维护它，因此三类退化只会在真机上暴露：
//   · 往返丢字段 → 重启后「每周 一三五 · 剩余 3 次」退化成每天 / 永远不停；
//   · 下一次到点算错 → 到点那一拍永远不成立（「设了却不生效」）或每拍重复触发；
//   · 坏值抛异常 → 存储文件被手改坏一次，程序起不来。
// 不碰文件系统、不碰显示器，全部靠纯逻辑断言。
#include <cstdint>
#include <cstdio>
#include <string>

#include "bright_schedule_store.h"
#include "timeutil.h"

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

constexpr int64_t kDayMs = 24LL * 60 * 60 * 1000;

// 测试统一用 UTC（offset = 0）：本地时区在 CI 机器上不可控，而本层的算法只依赖
// 「epoch + offset → 本地墙钟」，offset 传 0 时行为与真实环境完全同构。
int64_t at(const char* expr) { return timeutil::resolve_at(expr, 0, 0); }

bright_schedule::Entry make_entry(const std::string& id, int minute_of_day, int percent) {
  bright_schedule::Entry e;
  e.id = id;
  e.minute_of_day = minute_of_day;
  e.percent = percent;
  e.created_at_ms = at("2026-11-01 00:00");
  return e;
}

}  // namespace

int main() {
  // ── A：JSON 往返（重复日程 / 目标屏 / 结果文案都要一字不差） ──
  {
    bright_schedule::Store in;
    bright_schedule::Entry weekly = make_entry("b1", 8 * 60 + 30, 45);
    weekly.repeat = wake_repeat::Repeat::Weekly;
    weekly.weekdays = 0x2A;  // 周一 | 周三 | 周五
    weekly.repeat_remaining = 3;
    weekly.monitor_index = 1;
    weekly.monitor_name = "DISPLAY2";
    weekly.enabled = true;
    weekly.next_run_at_ms = 123456789;
    weekly.last_run_at_ms = 111111111;
    weekly.last_result = "显示器已断开，已退回全部屏";
    in.entries.push_back(weekly);
    in.entries.push_back(make_entry("b2", 22 * 60, 0));

    const auto out = bright_schedule::from_json(bright_schedule::to_json(in));
    CHECK(out.entries.size() == 2, "往返后条目数不变");
    if (out.entries.size() == 2) {
      const auto& e = out.entries[0];
      CHECK(e.id == "b1" && e.minute_of_day == 510 && e.percent == 45,
            "往返后 id / 时刻 / 亮度一致");
      CHECK(e.repeat == wake_repeat::Repeat::Weekly && e.weekdays == 0x2A &&
                e.repeat_remaining == 3,
            "往返后「每周 一三五 · 剩余 3 次」一致");
      CHECK(e.monitor_index == 1 && e.monitor_name == "DISPLAY2",
            "往返后目标屏一致（index + 设备名）");
      CHECK(e.next_run_at_ms == 123456789 && e.last_run_at_ms == 111111111,
            "往返后两个运行时刻一致");
      CHECK(e.last_result == "显示器已断开，已退回全部屏",
            "往返后中文结果文案一致（UTF-8 不被破坏）");
      CHECK(e.enabled, "往返后启用状态一致");
    }
  }

  // ── B：坏值容错（绝不抛异常） ──
  {
    CHECK(bright_schedule::from_json(nlohmann::json(nullptr)).entries.empty(),
          "null 输入不抛异常且无条目");
    CHECK(bright_schedule::from_json(nlohmann::json::array()).entries.empty(),
          "数组输入不抛异常且无条目");
    CHECK(bright_schedule::from_json(nlohmann::json::object()).entries.empty(),
          "缺少 entries 键不抛异常且无条目");

    const auto bad = nlohmann::json::parse(
        R"({"schemaVersion":1,"entries":[42,null,{"percent":"high"},
           {"id":"b1","minuteOfDay":9999,"percent":321,"monitorIndex":-9,
            "repeat":"weekly2","weekdays":511,"repeatRemaining":-3,"enabled":"yes",
            "nextRunAtMs":"soon"}]})");
    const auto out = bright_schedule::from_json(bad);
    // 前三个元素：非对象两个被跳过，缺 id 的那个必须被丢掉（没有 id 就取消不掉）。
    CHECK(out.entries.size() == 1, "非对象与缺 id 的条目被跳过");
    if (out.entries.size() == 1) {
      const auto& e = out.entries[0];
      CHECK(e.percent == 100, "越界亮度钳到 100");
      CHECK(e.minute_of_day >= 0 && e.minute_of_day < 24 * 60, "非法定点分钟规整到 0~1439");
      CHECK(e.monitor_index == -1, "越界目标屏下标按「全部屏」兜底");
      CHECK(e.repeat == wake_repeat::Repeat::Once, "无法识别的重复方式回退 once");
      CHECK(e.weekdays == 0x7F, "周几掩码清掉 bit7 以上的越界位");
      CHECK(e.repeat_remaining == 0, "负数剩余次数按「不限」处理");
      CHECK(e.next_run_at_ms == 0, "类型不符的运行时刻回退 0");
    }
  }

  // ── C：下一次到点 ──
  {
    // 2026-11-04 是周三（wake_repeat 的 0 = 周日）。
    CHECK(wake_repeat::weekday_of(at("2026-11-04 12:00"), 0) == 3, "基准日期确实是周三");

    // 一次性：今天该时刻还没到 → 今天；已过 → 明天。
    auto once = make_entry("o1", 8 * 60, 30);
    CHECK(bright_schedule::next_run_at_ms(once, at("2026-11-04 07:00"), 0) ==
              at("2026-11-04 08:00"),
          "一次性 08:00，07:00 求值 → 今天 08:00");
    CHECK(bright_schedule::next_run_at_ms(once, at("2026-11-04 09:00"), 0) ==
              at("2026-11-05 08:00"),
          "一次性 08:00，09:00 求值 → 明天 08:00（严格晚于现在）");

    // 每天：已过时刻顺延到明天。
    auto daily = make_entry("d1", 8 * 60, 30);
    daily.repeat = wake_repeat::Repeat::Daily;
    CHECK(bright_schedule::next_run_at_ms(daily, at("2026-11-04 09:00"), 0) ==
              at("2026-11-05 08:00"),
          "每天 08:00，09:00 求值 → 明天 08:00");

    // 工作日：周五晚求值 → 下周一（跳过周末）。
    auto weekdays = make_entry("wd1", 8 * 60, 30);
    weekdays.repeat = wake_repeat::Repeat::Weekdays;
    // 2026-11-06 是周五，2026-11-09 是周一。
    CHECK(wake_repeat::weekday_of(at("2026-11-06 12:00"), 0) == 5, "基准日期确实是周五");
    CHECK(bright_schedule::next_run_at_ms(weekdays, at("2026-11-06 09:00"), 0) ==
              at("2026-11-09 08:00"),
          "工作日 08:00，周五 09:00 求值 → 下周一 08:00");

    // 每周只勾周三：周三已过 → 下周三。
    auto weekly = make_entry("w1", 8 * 60, 30);
    weekly.repeat = wake_repeat::Repeat::Weekly;
    weekly.weekdays = 0x08;  // bit3 = 周三
    CHECK(bright_schedule::next_run_at_ms(weekly, at("2026-11-04 09:00"), 0) ==
              at("2026-11-11 08:00"),
          "每周三 08:00，周三 09:00 求值 → 下周三 08:00");

    // 排不出下一次的两种情形都返回 0（调用方据此判「无效计划」，不要留下永远不亮的行）。
    auto empty_mask = weekly;
    empty_mask.weekdays = 0;
    CHECK(bright_schedule::next_run_at_ms(empty_mask, at("2026-11-04 09:00"), 0) == 0,
          "每周但一个都没勾 → 排不出下一次（0）");
    auto disabled = daily;
    disabled.enabled = false;
    CHECK(bright_schedule::next_run_at_ms(disabled, at("2026-11-04 09:00"), 0) == 0,
          "已停用的条目不参与排程（0）");
  }

  // ── D：触发记账（last_run / 续排 / 次数用尽收链） ──
  {
    const int64_t now = at("2026-11-04 08:00:01");  // 心跳比计划时刻晚 1 秒

    auto once = make_entry("o1", 8 * 60, 40);
    once.next_run_at_ms = at("2026-11-04 08:00");
    CHECK(!bright_schedule::apply_fire(once, now, 0, "ok"), "一次性执行后不再续排");
    CHECK(!once.enabled && once.next_run_at_ms == 0, "一次性执行后停用并清空下次到点");
    CHECK(once.last_run_at_ms == at("2026-11-04 08:00"),
          "last_run 记计划时刻而不是实际执行时刻");
    CHECK(once.last_result == "ok", "结果文案落进条目");

    auto daily = make_entry("d1", 8 * 60, 40);
    daily.repeat = wake_repeat::Repeat::Daily;
    daily.repeat_remaining = 2;
    daily.next_run_at_ms = at("2026-11-04 08:00");
    CHECK(bright_schedule::apply_fire(daily, now, 0, "ok"), "限 2 次的每天计划执行后还有下一次");
    CHECK(daily.repeat_remaining == 1, "剩余次数递减到 1");
    CHECK(daily.next_run_at_ms == at("2026-11-05 08:00"), "下一次排到明天同一时刻");
    CHECK(daily.enabled, "还有下一次时保持启用");

    // 只剩 1 次：照常执行，执行完收链（不在别处数字数）。
    auto last = make_entry("d2", 8 * 60, 40);
    last.repeat = wake_repeat::Repeat::Daily;
    last.repeat_remaining = 1;
    last.next_run_at_ms = at("2026-11-04 08:00");
    CHECK(!bright_schedule::apply_fire(last, now, 0, "ok"), "最后一次执行后收链");
    CHECK(!last.enabled && last.next_run_at_ms == 0, "收链后停用并清空下次到点");

    // 不限次数（0）：一直续排，剩余仍是 0。
    auto forever = make_entry("d3", 8 * 60, 40);
    forever.repeat = wake_repeat::Repeat::Daily;
    forever.repeat_remaining = 0;
    forever.next_run_at_ms = at("2026-11-04 08:00");
    CHECK(bright_schedule::apply_fire(forever, now, 0, "ok"), "不限次数的计划始终续排");
    CHECK(forever.repeat_remaining == 0 && forever.enabled, "不限次数保持 0 且启用");
  }

  // ── E：文案 ──
  {
    auto once = make_entry("o1", 7 * 60 + 5, 30);
    CHECK(bright_schedule::describe(once) == std::string("一次性 07:05 · 30% · 全部屏"),
          "一次性条目的完整描述带上时刻与目标屏");

    auto weekly = make_entry("w1", 9 * 60, 80);
    weekly.repeat = wake_repeat::Repeat::Weekly;
    weekly.weekdays = 0x2A;
    weekly.repeat_remaining = 3;
    weekly.monitor_index = 1;
    weekly.monitor_name = "DISPLAY2";
    CHECK(bright_schedule::describe(weekly) ==
              std::string("每周 一三五 09:00 · 剩余 3 次 · 80% · DISPLAY2"),
          "重复条目的描述复用 wake_repeat::describe 并补上亮度与目标屏");
  }

  // ── F：剪枝（只清已停用的历史；生效中的条目一律留） ──
  {
    const int64_t now = 100 * kDayMs;
    bright_schedule::Store store;
    {
      auto old = make_entry("old", 8 * 60, 50);
      old.enabled = false;
      old.created_at_ms = now - 8 * kDayMs;
      old.last_run_at_ms = now - 8 * kDayMs;
      store.entries.push_back(old);
    }
    {
      auto active = make_entry("active", 8 * 60, 50);
      active.enabled = true;
      active.created_at_ms = now - 30 * kDayMs;  // 很老，但还在生效
      active.next_run_at_ms = now + kDayMs;
      store.entries.push_back(active);
    }
    {
      auto fresh = make_entry("fresh", 8 * 60, 50);
      fresh.enabled = false;
      fresh.created_at_ms = now - 1 * kDayMs;
      fresh.last_run_at_ms = now - 1 * kDayMs;
      store.entries.push_back(fresh);
    }
    {
      auto never = make_entry("never-run", 8 * 60, 50);
      never.enabled = false;
      never.created_at_ms = 0;  // 时刻缺失：保守保留
      store.entries.push_back(never);
    }

    const int removed = bright_schedule::prune(store, now);
    bool kept_active = false, kept_fresh = false, kept_never = false, kept_old = false;
    for (const auto& e : store.entries) {
      if (e.id == "active") kept_active = true;
      if (e.id == "fresh") kept_fresh = true;
      if (e.id == "never-run") kept_never = true;
      if (e.id == "old") kept_old = true;
    }
    CHECK(removed == 1, "只删掉一个已停用且两个时间都超期的条目");
    CHECK(!kept_old, "超期的停用条目确实被删除");
    CHECK(kept_active, "还在生效的老条目不被误删");
    CHECK(kept_fresh, "近期执行过的条目保留");
    CHECK(kept_never, "时刻缺失的条目不参与剪枝（保守保留）");
    CHECK(bright_schedule::prune(store, now) == 0, "重复剪枝幂等");
  }

  if (g_fail == 0) {
    std::printf("\n全部定时亮度计划测试通过\n");
    return 0;
  }
  std::printf("\n%d 项定时亮度计划测试失败\n", g_fail);
  return 1;
}
