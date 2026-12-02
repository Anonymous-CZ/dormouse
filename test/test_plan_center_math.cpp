// 单元测试：计划中心的聚合纯逻辑（src/plan_center_math.h）。
//
// 为什么需要它：计划中心把两条**完全独立**的链路（scheduler + plans.json、
// program_host + config.toml）聚合成一张列表，聚合错位的三种表现都不会立刻暴露：
//   · 来源标错 → 行内「取消」调用到另一条链的接口，删掉的是别的计划（或什么都没删）；
//   · 排序退化 → 待执行被历史记录挤到下面，用户以为计划没生效；
//   · 查不到软件名就跳过这一行 → 列表里少一条，而它是真实存在、还在跑的规则。
// 这一层刻意不依赖 GUI，因此可以用纯数据把这些契约钉死。
#include <cstdint>
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

#include "plan_center_math.h"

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

using plan_center::Row;
using plan_center::Source;

constexpr int64_t kNow = 1767259800000LL;  // 2026-01-01 09:30 UTC（与其它单测同一基准）

scheduler::ScheduleOut power_row(const std::string& id, const std::string& action,
                                 const std::string& status, int64_t due, int64_t created) {
  scheduler::ScheduleOut s;
  s.id = id;
  s.action = action;
  s.status = status;
  s.due_at_ms = due;
  s.created_at_ms = created;
  s.due_at_local = "due-" + id;
  s.created_at_local = "created-" + id;
  return s;
}

program_store::ProgramSchedule program_row(const std::string& id, const std::string& program_id,
                                           program_store::ProgramOperation op,
                                           program_store::Trigger trigger,
                                           const std::string& local_time, int64_t next_run,
                                           int64_t created) {
  program_store::ProgramSchedule p;
  p.id = id;
  p.program_id = program_id;
  p.operation = op;
  p.trigger = trigger;
  p.local_time = local_time;
  p.next_run_at_ms = next_run;
  p.created_at_ms = created;
  p.enabled = true;
  return p;
}

std::function<std::string(const std::string&)> name_lookup() {
  return [](const std::string& program_id) -> std::string {
    if (program_id == "p1") return "微信";
    if (program_id == "p2") return "Steam";
    return std::string();
  };
}

const Row* find_row(const std::vector<Row>& rows, plan_center::Source source,
                    const std::string& id) {
  for (const auto& row : rows) {
    if (row.source == source && row.id == id) return &row;
  }
  return nullptr;
}

// ── 聚合：两类来源各自的字段都要落对 ──
void test_build_power_rows() {
  std::vector<scheduler::ScheduleOut> power;
  // 一次性休眠（无重复描述）+ 工作日唤醒（有重复描述）
  power.push_back(power_row("s1", "sleep", "scheduled", kNow + 60000, kNow - 1000));
  scheduler::ScheduleOut weekly = power_row("s2", "wake", "armed", kNow + 90000, kNow - 2000);
  weekly.repeat = "weekly";
  weekly.repeat_minute_of_day = 8 * 60;
  weekly.repeat_weekdays = 0x2A;  // 周一 | 周三 | 周五
  weekly.repeat_remaining = 3;
  weekly.seconds_remaining = 90;
  weekly.label = "早班";
  power.push_back(weekly);

  const auto rows = plan_center::build(power, {}, name_lookup(), kNow, 0);
  CHECK(rows.size() == 2, "电源计划全部进入列表");
  const Row* once = find_row(rows, Source::Power, "s1");
  CHECK(once != nullptr && once->title == "睡眠" && once->detail.empty() &&
            once->status == "scheduled" && once->active,
        "一次性电源计划：标题只有动作名、没有重复描述、状态为待执行");
  const Row* weekly_row = find_row(rows, Source::Power, "s2");
  CHECK(weekly_row != nullptr && weekly_row->title == "唤醒 · 早班",
        "电源计划标题带备注");
  CHECK(weekly_row != nullptr && weekly_row->detail == "每周 一三五 08:00 · 剩余 3 次",
        "电源计划带出完整重复描述（含周几与剩余次数）");
  CHECK(weekly_row != nullptr && weekly_row->created_at_local == "created-s2",
        "电源计划的创建时间直接用快照里的本地串");
  CHECK(weekly_row != nullptr && weekly_row->seconds_remaining == 90,
        "已布防电源计划带出倒计时秒数");
  CHECK(plan_center::active_count(rows) == 2, "两条电源计划都算待执行");
}

void test_build_program_rows() {
  std::vector<program_store::ProgramSchedule> programs;
  programs.push_back(program_row("r1", "p1", program_store::ProgramOperation::Start,
                                 program_store::Trigger::Daily, "08:00", kNow + 3600000,
                                 kNow - 5000));
  // 工作日 + 剩余次数 + 记得标签
  program_store::ProgramSchedule limited = program_row(
      "r2", "p2", program_store::ProgramOperation::Stop, program_store::Trigger::Weekdays,
      "22:00", kNow + 7200000, kNow - 9000);
  limited.repeat_remaining = 3;
  programs.push_back(limited);
  // 已失效（跑完的一次性计划）
  program_store::ProgramSchedule done = program_row(
      "r3", "p1", program_store::ProgramOperation::Stop, program_store::Trigger::Once, "",
      kNow - 60000, kNow - 30000);
  done.enabled = false;
  done.last_run_at_ms = kNow - 60000;
  programs.push_back(done);
  // 指向已删除软件的残留规则：不能在列表里消失
  programs.push_back(program_row("r4", "gone", program_store::ProgramOperation::Start,
                                 program_store::Trigger::Daily, "07:00", kNow + 1800000,
                                 kNow - 1000));

  const auto rows = plan_center::build({}, programs, name_lookup(), kNow, 0);
  CHECK(rows.size() == 4, "四条软件计划全部进入列表");
  const Row* start = find_row(rows, Source::Program, "r1");
  CHECK(start != nullptr && start->title == "启动 微信" && start->target == "微信" &&
            start->action == "start",
        "软件计划标题 = 动作 + 软件名");
  CHECK(start != nullptr && start->detail == "每天 08:00", "软件计划带出重复描述");
  const Row* stop = find_row(rows, Source::Program, "r2");
  CHECK(stop != nullptr && stop->detail == "工作日 22:00 · 剩余 3 次",
        "软件计划带出工作日与剩余次数");
  const Row* done_row = find_row(rows, Source::Program, "r3");
  CHECK(done_row != nullptr && !done_row->active && done_row->status == "fired",
        "已失效且执行过的软件计划归入已结束");
  const Row* ghost = find_row(rows, Source::Program, "r4");
  CHECK(ghost != nullptr && ghost->title == "启动 未知软件",
        "软件名查不到的规则仍然列出（标题回退，不丢行）");
  CHECK(plan_center::active_count(rows) == 3, "三条启用中的软件计划算待执行");
}

// ── 排序与筛选 ──
void test_filter_and_sort() {
  std::vector<scheduler::ScheduleOut> power;
  // 待执行：到期 90s 与 60s；已结束：创建更早 / 更晚
  power.push_back(power_row("p-late", "sleep", "scheduled", kNow + 90000, kNow));
  power.push_back(power_row("p-soon", "sleep", "scheduled", kNow + 60000, kNow));
  power.push_back(power_row("p-old", "sleep", "fired", kNow - 90000, kNow - 90000));
  power.push_back(power_row("p-new", "sleep", "cancelled", kNow - 60000, kNow - 60000));

  const auto rows = plan_center::build(power, {}, name_lookup(), kNow, 0);
  const auto all = plan_center::apply_filter_and_sort(rows, 0);
  CHECK(all.size() == 4, "「全部」不丢行");
  CHECK(all[0].id == "p-soon" && all[1].id == "p-late",
        "待执行按到期时间升序（最近的排最前）");
  CHECK(all[2].id == "p-new" && all[3].id == "p-old",
        "已结束按创建时间倒序（最新创建的先列）");

  const auto active = plan_center::apply_filter_and_sort(rows, 1);
  CHECK(active.size() == 2 && active[0].id == "p-soon" && active[1].id == "p-late",
        "「待执行」筛选只留 active 行");

  const auto finished = plan_center::apply_filter_and_sort(rows, 2);
  CHECK(finished.size() == 2 && finished[0].id == "p-new" && finished[1].id == "p-old",
        "「已结束」筛选只留历史行");

  // 两类来源混排时，待执行一律在已结束之前（不管来源）
  std::vector<program_store::ProgramSchedule> programs;
  // 一次性计划执行完由调度器置 enabled = false（见 program_host::run_due_program_schedules），
  // 测试数据必须照这个真实状态构造，否则它会被算成一条「到期时间已过的待执行」而排在最前。
  program_store::ProgramSchedule fired = program_row(
      "r-done", "p1", program_store::ProgramOperation::Stop, program_store::Trigger::Once, "",
      kNow - 1000, kNow - 1000);
  fired.enabled = false;
  fired.last_run_at_ms = kNow - 1000;
  programs.push_back(fired);
  program_store::ProgramSchedule pending = program_row(
      "r-live", "p1", program_store::ProgramOperation::Start, program_store::Trigger::Daily,
      "08:00", kNow + 120000, kNow - 10);
  programs.push_back(pending);
  const auto mixed =
      plan_center::apply_filter_and_sort(plan_center::build(power, programs, name_lookup(), kNow, 0), 0);
  CHECK(mixed.size() == 6, "混排后条数正确");
  // 待执行三条按到期时间：p-soon(+60s) < p-late(+90s) < r-live(+120s)。
  // 软件计划必须按自己的到期时间插进电源计划之间，而不是整块挪到最前 / 最后。
  CHECK(mixed[0].id == "p-soon" && mixed[1].id == "p-late",
        "混排时最近的待执行排最前（跨来源按到期时间比较）");
  CHECK(mixed[2].source == Source::Program && mixed[2].id == "r-live",
        "软件计划按到期时间插在电源计划之后（不是整块挪位）");
  CHECK(!mixed.back().active, "末尾一定是已结束的行");
}

// ── 与 GUI 共享的文案 / 状态取值 ──
void test_shared_labels() {
  CHECK(std::string(plan_center::power_action_label("hibernate")) == std::string("休眠") &&
            std::string(plan_center::power_action_label("sleep")) == std::string("睡眠") &&
            std::string(plan_center::power_action_label("wake")) == std::string("唤醒"),
        "电源动作中文名与 gui/pages.h 的 action_label 一致");
  CHECK(std::string(plan_center::program_action_label("start")) == std::string("启动") &&
            std::string(plan_center::program_action_label("stop")) == std::string("停止"),
        "软件动作中文名");
  CHECK(std::string(plan_center::source_str(Source::Power)) == std::string("power") &&
            std::string(plan_center::source_str(Source::Program)) == std::string("program"),
        "来源字符串（取消动作按它分派）");

  // 状态取值必须落在 status_chip 认识的那四个里，否则列表会画成「已取消」。
  std::vector<scheduler::ScheduleOut> power;
  power.push_back(power_row("a", "sleep", "armed", kNow + 1000, kNow));
  std::vector<program_store::ProgramSchedule> programs;
  programs.push_back(program_row("b", "p1", program_store::ProgramOperation::Start,
                                 program_store::Trigger::Daily, "08:00", kNow + 1000, kNow));
  program_store::ProgramSchedule disabled = program_row(
      "c", "p1", program_store::ProgramOperation::Start, program_store::Trigger::Daily,
      "08:00", kNow + 1000, kNow);
  disabled.enabled = false;
  programs.push_back(disabled);
  const auto rows = plan_center::build(power, programs, name_lookup(), kNow, 0);
  bool statuses_ok = true;
  for (const auto& row : rows) {
    if (row.status != "scheduled" && row.status != "armed" && row.status != "fired" &&
        row.status != "cancelled") {
      statuses_ok = false;
    }
  }
  CHECK(statuses_ok, "所有行的状态取值都在 status_chip 的取值集合内");
  CHECK(find_row(rows, Source::Program, "b") != nullptr &&
            find_row(rows, Source::Program, "b")->status == "scheduled",
        "启用中的软件计划 = 待执行");
  CHECK(find_row(rows, Source::Program, "c") != nullptr &&
            find_row(rows, Source::Program, "c")->status == "cancelled",
        "从未执行就被停用的软件计划 = 已取消（不是「已执行」）");
}

}  // namespace

int main() {
  test_build_power_rows();
  test_build_program_rows();
  test_filter_and_sort();
  test_shared_labels();
  if (g_fail == 0) {
    std::printf("\n全部计划中心聚合测试通过\n");
    return 0;
  }
  std::printf("\n%d 项计划中心聚合测试失败\n", g_fail);
  return 1;
}
