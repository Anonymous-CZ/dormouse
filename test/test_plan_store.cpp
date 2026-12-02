// 单元测试：计划持久化的纯逻辑（JSON 往返 / 7 天剪枝边界 / 坏值容错）。
//
// 为什么需要它：plans.json 是**运行数据**，用户不会（也不该）去维护它，因此它的三类退化
// 只会在真机上、且往往在一次崩溃或手动清理之后才暴露：
//   · 往返丢字段 → 重启后计划的重复日程 / 标签 / 状态凭空变化（「每天 07:30」变成一次性）；
//   · 剪枝按错的时间基准 → 要么把明天就该执行的唤醒计划删掉，要么历史条目永远不清理；
//   · 坏值抛异常 → 存储文件被手改坏一次，客户端直接起不来。
// 这三条都靠纯逻辑断言兜住，不需要真实文件系统。
#include <cstdint>
#include <cstdio>
#include <string>

#include "plan_store.h"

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

plan_store::Plan make_plan(const std::string& id, const std::string& action,
                           const std::string& status, int64_t created, int64_t due) {
  plan_store::Plan p;
  p.id = id;
  p.action = action;
  p.status = status;
  p.created_at_ms = created;
  p.due_at_ms = due;
  p.label = "标签" + id;
  return p;
}

}  // namespace

int main() {
  // ── A：JSON 往返 ──
  {
    plan_store::Store in;
    plan_store::Plan wake = make_plan("s1", "wake", "armed", 1000, 2000);
    wake.repeat = wake_repeat::Repeat::Daily;
    wake.repeat_minute_of_day = 7 * 60 + 30;
    in.plans.push_back(wake);
    in.plans.push_back(make_plan("s2", "hibernate", "fired", 3000, 4000));

    const auto out = plan_store::from_json(plan_store::to_json(in));
    CHECK(out.plans.size() == 2, "往返后条目数不变");
    if (out.plans.size() == 2) {
      CHECK(out.plans[0].id == "s1" && out.plans[0].action == "wake" &&
                out.plans[0].status == "armed",
            "往返后 id / 动作 / 状态一致");
      CHECK(out.plans[0].label == "标签s1", "往返后中文标签一致（UTF-8 不被转义破坏）");
      CHECK(out.plans[0].created_at_ms == 1000 && out.plans[0].due_at_ms == 2000,
            "往返后两个时刻一致");
      CHECK(out.plans[0].repeat == wake_repeat::Repeat::Daily &&
                out.plans[0].repeat_minute_of_day == 450,
            "往返后重复日程（每天 07:30）一致");
      CHECK(out.plans[1].repeat == wake_repeat::Repeat::Once, "一次性计划的重复方式保持 once");
    }
  }

  // ── A2：3.14.0 新增字段往返（每周指定星期 + 剩余次数） ──
  // 少存任一个都会静默退化：掩码丢了「每周 一三五」变每天，次数丢了链永远不停。
  {
    plan_store::Store in;
    plan_store::Plan weekly = make_plan("w1", "sleep", "scheduled", 1000, 2000);
    weekly.repeat = wake_repeat::Repeat::Weekly;
    weekly.repeat_minute_of_day = 8 * 60;
    weekly.repeat_weekdays = 0x2A;  // 周一 | 周三 | 周五
    weekly.repeat_remaining = 3;
    in.plans.push_back(weekly);
    in.plans.push_back(make_plan("w2", "wake", "armed", 1000, 2000));  // 无重复的普通条目

    const auto out = plan_store::from_json(plan_store::to_json(in));
    CHECK(out.plans.size() == 2, "新字段往返后条目数不变");
    if (out.plans.size() == 2) {
      CHECK(out.plans[0].repeat == wake_repeat::Repeat::Weekly &&
                out.plans[0].repeat_weekdays == 0x2A && out.plans[0].repeat_remaining == 3,
            "往返后「每周 一三五 · 剩余 3 次」一致");
      const auto spec = out.plans[0].repeat_spec();
      CHECK(wake_repeat::describe(spec) == std::string("每周 一三五 08:00 · 剩余 3 次"),
            "往返后能拼出同一句列表描述");
      CHECK(out.plans[1].repeat_weekdays == 0 && out.plans[1].repeat_remaining == 0,
            "普通条目的新字段保持默认 0");
    }
  }

  // ── A3：旧文件（3.13.0 及更早，没有新字段）读进来必须是逐字不变的旧语义 ──
  {
    const auto legacy = nlohmann::json::parse(
        R"({"schemaVersion":1,"plans":[{"id":"s1","action":"wake","label":"每天",
           "dueAtMs":2000,"createdAtMs":1000,"status":"armed","repeat":"daily","repeatMinute":450}]})");
    const auto out = plan_store::from_json(legacy);
    CHECK(out.plans.size() == 1, "旧文件仍能读出条目");
    if (out.plans.size() == 1) {
      CHECK(out.plans[0].repeat == wake_repeat::Repeat::Daily &&
                out.plans[0].repeat_minute_of_day == 450,
            "旧文件的重复日程原样读出");
      CHECK(out.plans[0].repeat_weekdays == 0 && out.plans[0].repeat_remaining == 0,
            "缺失的新字段回退默认值（不限次数、无周几掩码）");
    }
  }

  // ── B：坏值容错（绝不抛异常，读不懂的条目一律惰性） ──
  {
    auto empty = plan_store::from_json(nlohmann::json(nullptr));
    CHECK(empty.plans.empty(), "null 输入不抛异常且无条目");
    empty = plan_store::from_json(nlohmann::json::array());
    CHECK(empty.plans.empty(), "数组输入不抛异常且无条目");
    empty = plan_store::from_json(nlohmann::json::object());
    CHECK(empty.plans.empty(), "缺少 plans 键不抛异常且无条目");

    // plans 里混入非对象元素、字段类型全错、取值无法识别
    const auto bad = nlohmann::json::parse(
        R"({"schemaVersion":1,"plans":[42,null,{"id":7,"action":"boom","status":"??",
           "dueAtMs":"soon","createdAtMs":{},"label":[],"repeat":"weekly2","repeatMinute":"x"}]})");
    const auto out = plan_store::from_json(bad);
    CHECK(out.plans.size() == 1, "plans 里的非对象元素被跳过");
    if (out.plans.size() == 1) {
      const auto& p = out.plans[0];
      // 两条硬约束：读不懂的动作不变成意外的电源动作，读不懂的状态不变成「待执行」。
      CHECK(p.action == "sleep", "无法识别的动作回退 sleep");
      CHECK(p.status == "cancelled", "无法识别的状态回退 cancelled（惰性，不会被执行）");
      CHECK(p.due_at_ms == 0 && p.created_at_ms == 0, "类型不符的时刻回退 0");
      CHECK(p.label.empty(), "类型不符的标签回退空串");
      CHECK(p.repeat == wake_repeat::Repeat::Once, "无法识别的重复方式回退 once");
      CHECK(p.repeat_minute_of_day >= 0 && p.repeat_minute_of_day < 24 * 60,
            "非法定点分钟被规整到 0~1439");
      CHECK(p.repeat_weekdays == 0 && p.repeat_remaining == 0,
            "缺失的新字段回退 0（不限次数、无周几掩码）");
    }

    // 新字段的越界值：掩码清高位、负数次数按「不限」而不是原样落盘
    //（负数会让 next_spec_after_fire 走「不限」分支，快照/文件里却躺着个负数）。
    const auto bad_new = nlohmann::json::parse(
        R"({"plans":[{"id":"b1","action":"wake","status":"armed","repeat":"weekly",
           "repeatMinute":480,"repeatWeekdays":511,"repeatRemaining":-3}]})");
    const auto parsed = plan_store::from_json(bad_new);
    CHECK(parsed.plans.size() == 1, "含越界新字段的条目仍能读出");
    if (parsed.plans.size() == 1) {
      CHECK(parsed.plans[0].repeat_weekdays == 0x7F, "周几掩码清掉 bit7 以上的越界位");
      CHECK(parsed.plans[0].repeat_remaining == 0, "负数剩余次数按「不限」处理");
    }
  }

  // ── C：7 天剪枝（创建 / 到期取较晚者） ──
  {
    const int64_t now = 100 * kDayMs;
    plan_store::Store store;
    store.plans.push_back(make_plan("old", "sleep", "fired", now - 8 * kDayMs, now - 8 * kDayMs));
    store.plans.push_back(make_plan("future", "wake", "armed", now - 8 * kDayMs, now + kDayMs));
    store.plans.push_back(make_plan("fresh", "sleep", "fired", now - 1 * kDayMs, now - 1 * kDayMs));
    // 边界：正好 7 天前不算「超过」；多 1 毫秒才算。
    store.plans.push_back(make_plan("edge-keep", "sleep", "fired", now - 7 * kDayMs,
                                    now - 7 * kDayMs));
    store.plans.push_back(make_plan("edge-drop", "sleep", "fired", now - 7 * kDayMs - 1,
                                    now - 7 * kDayMs - 1));
    // 时刻缺失（0）的条目保守保留：宁可留一条死历史，也不猜它的年龄。
    store.plans.push_back(make_plan("no-time", "sleep", "fired", 0, 0));

    const int removed = plan_store::prune(store, now);
    bool kept_future = false, kept_edge = false, kept_none = false, kept_dropped = false;
    for (const auto& p : store.plans) {
      if (p.id == "future") kept_future = true;
      if (p.id == "edge-keep") kept_edge = true;
      if (p.id == "no-time") kept_none = true;
      if (p.id == "old" || p.id == "edge-drop") kept_dropped = true;
    }
    CHECK(removed == 2, "只删掉两个时间都超期的条目（old + edge-drop）");
    CHECK(!kept_dropped, "两个时间都超期的条目确实被删除");
    CHECK(kept_future, "到期时间还在未来的老计划不被误删");
    CHECK(kept_edge, "正好 7 天前的条目不被删除（严格大于才算超期）");
    CHECK(kept_none, "时刻缺失的条目不参与剪枝（保守保留）");
    CHECK(store.plans.size() == 4, "剪枝后剩余 4 条");

    // 幂等：同一时刻再剪一次不再删任何东西
    CHECK(plan_store::prune(store, now) == 0, "重复剪枝幂等（第二次删 0 条）");
  }

  if (g_fail == 0) {
    std::printf("\n全部计划持久化测试通过\n");
    return 0;
  }
  std::printf("\n%d 项计划持久化测试失败\n", g_fail);
  return 1;
}
