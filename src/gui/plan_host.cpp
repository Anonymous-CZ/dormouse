// 计划持久化宿主实现（设计说明见 plan_host.h）。
#include "gui/plan_host.h"

#include <string>
#include <utility>
#include <vector>

#include "config_store.h"
#include "gui/overlays.h"
#include "gui/runtime.h"
#include "nlohmann/json.hpp"
#include "plan_store.h"
#include "scheduler.h"

namespace gui::plan_host {

namespace {

// 落盘防抖窗口：与 settings_host 的 2s 同一量级 —— 用户连点几个快捷布防只写一次文件。
constexpr int64_t kDebounceMs = 2000;
// 写失败后的重试间隔。不复用防抖窗口（2s）的原因：磁盘满 / 权限被拒时 2s 一次打盘会拖慢
// UI，5s 一次足够在问题解决后自动恢复。
constexpr int64_t kRetryMs = 5000;

std::wstring plan_path() { return config_store::data_file_path(L"plans.json"); }

plan_store::Plan to_plan(const scheduler::ScheduleOut& s) {
  plan_store::Plan p;
  p.id = s.id;
  p.action = s.action;
  p.label = s.label;
  p.due_at_ms = s.due_at_ms;
  p.created_at_ms = s.created_at_ms;
  p.status = s.status;
  p.repeat = wake_repeat::parse(s.repeat);
  p.repeat_minute_of_day = s.repeat_minute_of_day;
  // 3.14.0：周几掩码与剩余次数必须一起落盘 —— 少存一个，重启后「每周 一三五」会退化成
  // 每天（掩码丢了）或一条永远不停的链（次数丢了）。
  p.repeat_weekdays = s.repeat_weekdays;
  p.repeat_remaining = s.repeat_remaining;
  return p;
}

scheduler::Schedule to_schedule(const plan_store::Plan& p) {
  scheduler::Schedule s;
  s.id = p.id;
  s.action = scheduler::action_parse(p.action).value_or(scheduler::Action::Sleep);
  s.label = p.label;
  s.due_at_ms = p.due_at_ms;
  s.created_at_ms = p.created_at_ms;
  // 读不懂的状态按「已取消」收起（惰性历史），绝不当成待执行 —— 那会让一条手改坏的记录
  // 在启动之后真的把机器休眠掉。
  s.status = scheduler::status_parse(p.status).value_or(scheduler::Status::Cancelled);
  s.repeat = p.repeat;
  s.repeat_minute_of_day = p.repeat_minute_of_day;
  s.repeat_weekdays = p.repeat_weekdays;
  s.repeat_remaining = p.repeat_remaining;
  return s;
}

// 读文件 → 解析 → 剪枝。任何一步失败都按「没有历史计划」处理，绝不让程序起不来。
plan_store::Store load_store(int* pruned_out) {
  if (pruned_out != nullptr) *pruned_out = 0;
  const std::string text = config_store::read_text_file(plan_path());
  if (text.empty()) return plan_store::Store{};

  plan_store::Store store;
  try {
    store = plan_store::from_json(nlohmann::json::parse(text));
  } catch (const std::exception&) {
    // 语法错误（用户正在手改 / 写到一半掉电）：不覆盖文件，也不认为它有内容。
    return plan_store::Store{};
  }
  const int pruned = plan_store::prune(store, now_ms());
  if (pruned_out != nullptr) *pruned_out = pruned;
  return store;
}

// 立即写盘：快照 → 剪枝 → 原子写。失败时保持脏标记并推迟重试，返回是否成功。
bool save(UiState& st, scheduler::SchedulerApp& app) {
  const int64_t now = now_ms();
  st.plan_persist.seen_revision = app.revision();

  plan_store::Store store;
  const auto schedules = app.snapshot();
  store.plans.reserve(schedules.size());
  for (const auto& s : schedules) store.plans.push_back(to_plan(s));
  // 写出去的永远是不超过 7 天的集合：只在启动时剪枝的话，长跑（几天不重启）的机器上
  // 文件会一直留着超期条目。
  plan_store::prune(store, now);

  std::string text;
  try {
    // error_handler::replace：标签里若混进非法 UTF-8（手改过的存储文件），dump 默认会抛
    // type_error.316，那会让落盘永久失败。替换掉坏字节即可，不值得为它丢掉整个文件。
    text = plan_store::to_json(store).dump(2, ' ', false,
                                           nlohmann::json::error_handler_t::replace);
  } catch (const std::exception&) {
    text.clear();
  }
  if (text.empty() || !config_store::write_text_file_atomic(plan_path(), text)) {
    st.plan_persist.dirty = true;
    st.plan_persist.deadline_ms = now + kRetryMs;
    // 刻意不弹 Toast：写盘失败会在每一拍重试，弹一条就是刷屏；计划本身仍在内存里正常调度。
    return false;
  }
  st.plan_persist.dirty = false;
  st.plan_persist.deadline_ms = 0;
  return true;
}

}  // namespace

void init(UiState& st, scheduler::SchedulerApp& app) {
  int pruned = 0;
  const plan_store::Store store = load_store(&pruned);

  // 先记录启动时的修订号：恢复动作本身不是「用户改了计划」，不该触发一次落盘。
  st.plan_persist.seen_revision = app.revision();
  st.plan_persist.dirty = false;
  st.plan_persist.deadline_ms = 0;

  if (!store.plans.empty()) {
    std::vector<scheduler::Schedule> plans;
    plans.reserve(store.plans.size());
    for (const auto& p : store.plans) plans.push_back(to_schedule(p));

    const scheduler::SchedulerApp::RestoreResult res = app.restore_plans(std::move(plans));
    st.plan_persist.seen_revision = app.revision();
    if (res.arm_failed > 0) {
      // 必须说出来：用户看到计划列表回来了，会默认「到点就会醒」，而这几条其实没有 RTC 闹钟。
      toast_queue().push("已恢复 " + std::to_string(res.total) + " 条计划，其中 " +
                             std::to_string(res.arm_failed) + " 条唤醒未能布防（见唤醒页）",
                         Tone::Caution);
    }
    st.plan_persist.dirty = res.arm_failed > 0;  // 布防失败改了状态，落盘让文件与内存一致
  }

  // 剪枝掉的条目只在内存里消失，文件要等下一次落盘才干净 —— 这里主动排一次，
  // 免得「7 天前的历史」在用户什么都不做时一直留在文件里。
  if (pruned > 0) st.plan_persist.dirty = true;
}

void tick(UiState& st, scheduler::SchedulerApp& app) {
  const uint64_t revision = app.revision();
  if (revision != st.plan_persist.seen_revision) {
    st.plan_persist.seen_revision = revision;
    st.plan_persist.dirty = true;
    st.plan_persist.deadline_ms = now_ms() + kDebounceMs;
  }
  if (!st.plan_persist.dirty) return;
  if (now_ms() < st.plan_persist.deadline_ms) return;
  save(st, app);
}

void flush(UiState& st, scheduler::SchedulerApp& app) {
  if (!st.plan_persist.dirty) return;
  save(st, app);
}

}  // namespace gui::plan_host
