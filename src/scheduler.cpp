// 计划调度器实现。
//
// 多定时器并存（3.10.0）下的三条硬约束，改动前先读：
//   1) wakes_ 是 RTC 句柄的唯一持有者，power::release_wake_timer 是唯一释放路径，且每条只
//      释放一次 —— 摘除（take_wake_timer_locked / erase）与释放必须成对，任何提前 return
//      都可能留下再也无人释放的句柄（进程内泄漏 + 用户设的闹钟凭空消失）；
//   2) tick 各步顺序不可打乱：0) 保持清醒判定 → 0.5) 补位 / 续排 → 1) 提前量提醒 →
//      2) 到期电源动作 → 3) 回收到期句柄。句柄一旦被 3) 回收，「闹钟响过」这个事实就再也
//      查不到，保持清醒窗口永不启动；
//   3) 内核调用（arm / release / signaled）要么在锁外（arm / release），要么是廉价查询
//      （signaled，与句柄的生命周期判定留在同一把锁内，避免「快照里的句柄已被撤销」这一
//      窗口里调用 WaitForSingleObject —— 释放后的句柄值可能被系统复用）。
#include "scheduler.h"

#include <algorithm>
#include <chrono>
#include <stdexcept>
#include <thread>
#include <utility>

#include "power.h"
#include "power_remind.h"
#include "timeutil.h"
#include "wake_outcome.h"
#include "wake_rtc.h"

namespace scheduler {

namespace {

// 事件队列上限：正常情况下 UI 线程 200ms 排空一次，长度个位数；这里只兜底防无限增长
// （UI 线程若长时间卡住，宁可丢新事件，也不让调度线程越积越多）。
constexpr size_t kMaxNotices = 32;

// 两拍之间超过这个空档就认为进程被冻结过（机器睡着 / 休眠）。
// 调度线程每 500ms 一拍，5s 的空档只可能是被冻结；误判无害（机器其实醒着时判成
// 「已执行」—— 见 tick 里 0) 步的说明）。
constexpr int64_t kFreezeGapMs = 5000;

// 必须在持有 mutex_ 时调用。
void push_notice_locked(std::vector<Notice>& queue, const Notice& n) {
  if (queue.size() >= kMaxNotices) return;
  queue.push_back(n);
}

// 解析 next_id() 生成的 "s<数字>" 形式 id，得到其中的序号。无法解析（手改坏的存储文件、
// 旧版本格式）返回 nullopt，调用方按「重新分配」处理。
std::optional<uint64_t> parse_seq(const std::string& id) {
  if (id.size() < 2 || id[0] != 's') return std::nullopt;
  uint64_t value = 0;
  for (size_t i = 1; i < id.size(); ++i) {
    const char c = id[i];
    if (c < '0' || c > '9') return std::nullopt;
    value = value * 10 + static_cast<uint64_t>(c - '0');
    if (value > 1000000000ULL) return std::nullopt;  // 明显不是本程序生成的序号
  }
  return value;
}

// 「这条计划的重复日程与快照里那份完全一致吗」。续排 / 收链都在锁外做了动作（布防、取 id），
// 提交前必须用它校验「这期间没人动过」—— 只看 mode 与定点分钟会漏掉「用户/远程改了周几或
// 次数」这一类改动，那会让刚改好的设置被上一拍的旧快照覆盖回去。
bool same_repeat(const Schedule& a, const Schedule& b) {
  return a.repeat == b.repeat && a.repeat_minute_of_day == b.repeat_minute_of_day &&
         wake_repeat::normalize_weekdays(a.repeat_weekdays) ==
             wake_repeat::normalize_weekdays(b.repeat_weekdays) &&
         a.repeat_remaining == b.repeat_remaining;
}

// 把一条计划的重复语义清回「一次性」（撤销 / 收链都必须做，否则 tick 会把它排回来）。
void clear_repeat_locked(Schedule& s) {
  s.repeat = wake_repeat::Repeat::Once;
  s.repeat_weekdays = 0;
  s.repeat_remaining = 0;
}

}  // namespace

const char* action_str(Action a) {
  switch (a) {
    case Action::Hibernate:
      return "hibernate";
    case Action::Sleep:
      return "sleep";
    case Action::Wake:
      return "wake";
  }
  return "sleep";
}

std::optional<Action> action_parse(const std::string& s) {
  if (s == "hibernate") return Action::Hibernate;
  if (s == "sleep") return Action::Sleep;
  if (s == "wake") return Action::Wake;
  return std::nullopt;
}

const char* status_str(Status s) {
  switch (s) {
    case Status::Scheduled:
      return "scheduled";
    case Status::Armed:
      return "armed";
    case Status::Fired:
      return "fired";
    case Status::LateFired:
      return "late";
    case Status::Cancelled:
      return "cancelled";
  }
  return "cancelled";
}

std::optional<Status> status_parse(const std::string& s) {
  if (s == "scheduled") return Status::Scheduled;
  if (s == "armed") return Status::Armed;
  if (s == "fired") return Status::Fired;
  if (s == "late") return Status::LateFired;
  if (s == "cancelled") return Status::Cancelled;
  return std::nullopt;
}

SchedulerApp::SchedulerApp(std::string listen, std::string token, RtcHook rtc_hook)
    : listen_(std::move(listen)), token_(std::move(token)), start_epoch_ms_(power::now_epoch_ms()) {
  if (rtc_hook) {
    rtc_hook_ = std::move(rtc_hook);
  } else {
    // 默认实现：真的去任务计划程序注册 / 注销「唤醒计算机运行此任务」的任务。
    // 它是**从休眠里回来**的唯一途径（用户态定时器只能唤醒睡眠，见 wake_rtc.h）。
    rtc_hook_ = [](const RtcRequest& req) {
      switch (req.kind) {
        case RtcRequest::Kind::Arm: {
          std::string error;
          return wake_rtc::arm(req.schedule_id, req.due_at_ms, power::local_offset_ms(), error);
        }
        case RtcRequest::Kind::Disarm:
          wake_rtc::disarm(req.schedule_id);
          return true;
        case RtcRequest::Kind::CleanupStale:
          wake_rtc::cleanup_stale(req.live_ids);
          return true;
      }
      return true;
    };
  }
}

// 把任务计划程序里的「RTC 唤醒任务」与计划表对齐，并执行挂起的操作。
//
// 每拍对齐一次，而不是在每个改动点手动同步：建计划 / 撤销 / 到点收链 / 重复续排 /
// 启动恢复都会自动反映过去 —— 漏一处就留下一个「到点把机器叫醒」的残留任务（用户会在
// 某个早已取消的时刻被莫名其妙叫醒）。
//
// 锁外执行 schtasks（几百毫秒）；锁内只算差异。
void SchedulerApp::sync_rtc_tasks(int64_t now) {
  std::vector<RtcRequest> pending;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    // 期望状态：已布防（Armed）的唤醒计划一一对应一条任务。
    std::vector<std::pair<std::string, int64_t>> want;
    std::vector<std::string> live_ids;
    for (const Schedule& s : schedules_) {
      if (s.action != Action::Wake) continue;
      live_ids.push_back(s.id);
      if (s.status != Status::Armed) continue;
      want.emplace_back(s.id, s.due_at_ms);
    }
    // 启动时清一次残留（进程被强杀等留下的任务）。
    if (!rtc_cleaned_) {
      rtc_cleaned_ = true;
      RtcRequest req;
      req.kind = RtcRequest::Kind::CleanupStale;
      req.live_ids = live_ids;
      pending.push_back(std::move(req));
    }
    // 已登记但不再需要 → 注销（含到期时刻变了的情况：先注销旧的再注册新的）。
    std::vector<std::string> to_disarm;
    for (const auto& entry : rtc_armed_) {
      bool keep = false;
      for (const auto& w : want) {
        if (w.first == entry.first) {
          keep = true;
          break;
        }
      }
      if (keep) continue;
      to_disarm.push_back(entry.first);
    }
    for (const std::string& id : to_disarm) {
      RtcRequest req;
      req.kind = RtcRequest::Kind::Disarm;
      req.schedule_id = id;
      pending.push_back(std::move(req));
      rtc_armed_.erase(id);
    }
    // 需要但没登记 → 注册（失败时 30 秒后再试，别每拍重试）。
    const bool may_arm = now >= rtc_retry_not_before_ms_;
    for (const auto& w : want) {
      const auto it = rtc_armed_.find(w.first);
      if (it != rtc_armed_.end() && it->second == w.second) continue;
      if (!may_arm) continue;
      RtcRequest req;
      req.kind = RtcRequest::Kind::Arm;
      req.schedule_id = w.first;
      req.due_at_ms = w.second;
      pending.push_back(std::move(req));
      rtc_armed_[w.first] = w.second;
    }
  }
  if (!rtc_hook_) return;
  for (const RtcRequest& req : pending) {
    const bool ok = rtc_hook_(req);
    if (req.kind == RtcRequest::Kind::Arm && !ok) {
      // 注册失败：撤掉记账，30 秒后再试（否则这条计划永远不会有 RTC 唤醒）。
      std::lock_guard<std::mutex> lock(mutex_);
      rtc_armed_.erase(req.schedule_id);
      rtc_retry_not_before_ms_ = power::now_epoch_ms() + 30000;
      // 第一次失败要**说给用户听**：否则「配了唤醒但机器在休眠里醒不过来」完全没有
      // 线索（2026-12-19 实机：程序跑在被限制写入的目录里，写不出任务 XML，RTC 唤醒
      // 静默没布上，界面还显示「已布防」）。
      if (!rtc_arm_failure_notified_) {
        rtc_arm_failure_notified_ = true;
        Notice n;
        n.kind = Notice::Kind::WakeArmFailed;
        n.action = Action::Wake;
        n.schedule_id = req.schedule_id;
        push_notice_locked(notices_, n);
      }
    }
  }
}

std::string SchedulerApp::next_id() {
  // seq_ 共享计数器，跨线程（tick / 各请求线程）自增必须加锁。
  std::lock_guard<std::mutex> lock(mutex_);
  char buf[32];
  snprintf(buf, sizeof(buf), "s%llu", static_cast<unsigned long long>(seq_++));
  return std::string(buf);
}

Schedule* SchedulerApp::find_schedule_locked(const std::string& id) {
  for (auto& s : schedules_) {
    if (s.id == id) return &s;
  }
  return nullptr;
}

WakeTimer* SchedulerApp::find_wake_timer_locked(const std::string& schedule_id) {
  for (auto& w : wakes_) {
    if (w.schedule_id == schedule_id) return &w;
  }
  return nullptr;
}

std::optional<WakeTimer> SchedulerApp::take_wake_timer_locked(const std::string& schedule_id) {
  for (auto it = wakes_.begin(); it != wakes_.end(); ++it) {
    if (it->schedule_id == schedule_id) {
      const WakeTimer taken = *it;
      wakes_.erase(it);
      return taken;
    }
  }
  return std::nullopt;
}

Schedule SchedulerApp::create_schedule(Action action, int64_t due_at_ms, std::string label) {
  const int64_t now = power::now_epoch_ms();
  if (action != Action::Wake && due_at_ms < now) {
    throw std::runtime_error("目标时间已过");
  }
  const std::string id = next_id();
  if (action == Action::Wake && due_at_ms <= now) {
    throw std::runtime_error("唤醒时间必须在未来");
  }
  // 幂等性极高的一步先做完，再抢锁提交：arm_wake_timer 失败时**什么都还没改**
  //（3.9.x 会在布防前先撤销旧布防，多定时器并存后这条路已经不存在）。
  const int64_t handle = action == Action::Wake ? power::arm_wake_timer(due_at_ms) : 0;

  Schedule schedule;
  schedule.id = id;
  schedule.action = action;
  schedule.label = std::move(label);
  schedule.due_at_ms = due_at_ms;
  schedule.status = action == Action::Wake ? Status::Armed : Status::Scheduled;
  schedule.created_at_ms = now;

  // 定时器条目与计划条目在**同一把锁**内落定：两者一一对应是本类的不变式，
  // 分开提交会让 tick 看到「有定时器但没有计划」的中间态。
  std::lock_guard<std::mutex> lock(mutex_);
  if (action == Action::Wake) {
    wakes_.push_back(WakeTimer{handle, due_at_ms, id});
  }
  schedules_.push_back(schedule);
  ++revision_;
  notify_new_schedule_locked(now);
  return schedule;
}

bool SchedulerApp::mark_wake_repeating(const std::string& id, const wake_repeat::Spec& spec) {
  // Weekly 但一个星期都没勾：拒绝，不落这条设置（见头文件里的说明）。
  if (wake_repeat::is_repeating(spec) && wake_repeat::mask_of(spec) == 0) return false;
  std::lock_guard<std::mutex> lock(mutex_);
  Schedule* s = find_schedule_locked(id);
  if (s == nullptr) return false;
  s->repeat = spec.mode;
  s->repeat_minute_of_day = wake_repeat::normalize_minute_of_day(spec.minute_of_day);
  s->repeat_weekdays = wake_repeat::normalize_weekdays(spec.weekdays);
  // 负数（手改存储 / 远程报文的越界值）统一按「不限」处理，不要写成一个负的剩余次数：
  // 那会让 next_spec_after_fire 走 `remaining <= 0 → 原样续排` 这条**不限**分支，
  // 表面看还行，但快照/落盘里会一直躺着一个负数。
  s->repeat_remaining = spec.remaining > 0 ? spec.remaining : 0;
  ++revision_;
  return true;
}

bool SchedulerApp::mark_wake_repeating(const std::string& id, wake_repeat::Repeat mode,
                                       int minute_of_day) {
  wake_repeat::Spec spec;
  spec.mode = mode;
  spec.minute_of_day = minute_of_day;
  // 旧调用点不会传 Weekly；真要传，按工作日掩码兜底（与 next_due 的旧重载同一口径），
  // 不让新枚举值悄悄落进 Once 分支变成「设了却不响」。
  spec.weekdays = mode == wake_repeat::Repeat::Weekly ? wake_repeat::kWeekdaysMask : 0;
  return mark_wake_repeating(id, spec);
}

bool SchedulerApp::cancel_schedule(const std::string& id) {
  std::optional<WakeTimer> taken;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    Schedule* s = find_schedule_locked(id);
    if (s == nullptr || (s->status != Status::Scheduled && s->status != Status::Armed)) {
      return false;
    }
    s->status = Status::Cancelled;
    // 撤销 = 之后不再自动续排。少了这一句，用户点「删除计划」后 tick 还会把下一次布防回来
    //（多定时器并存后这条链只挂在计划条目上，清掉它就等于掐断）。
    clear_repeat_locked(*s);
    taken = take_wake_timer_locked(id);
    ++revision_;
  }
  if (taken.has_value()) power::release_wake_timer(taken->handle);
  return true;
}

int SchedulerApp::cancel_wake() {
  std::vector<WakeTimer> taken;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (wakes_.empty()) return 0;
    taken.swap(wakes_);
    for (const auto& w : taken) {
      Schedule* s = find_schedule_locked(w.schedule_id);
      if (s != nullptr && s->status == Status::Armed) {
        s->status = Status::Cancelled;
        clear_repeat_locked(*s);
      }
    }
    ++revision_;
  }
  for (const auto& w : taken) power::release_wake_timer(w.handle);
  return static_cast<int>(taken.size());
}

int SchedulerApp::cancel_hibernate() {
  std::lock_guard<std::mutex> lock(mutex_);
  int revoked = 0;
  for (auto& s : schedules_) {
    if (s.action != Action::Hibernate) continue;
    if (s.status != Status::Scheduled && s.status != Status::Armed) continue;
    s.status = Status::Cancelled;
    // 撤销 = 之后不再自动续排；不清重复标记的话，用户点完撤销下一拍又会被排回来。
    clear_repeat_locked(s);
    ++revoked;
  }
  if (revoked > 0) ++revision_;
  return revoked;
}

std::optional<WakeStatus> SchedulerApp::wake_status() {
  std::lock_guard<std::mutex> lock(mutex_);
  const WakeTimer* best = nullptr;
  for (const auto& w : wakes_) {
    if (best == nullptr || w.due_at_ms < best->due_at_ms) best = &w;
  }
  if (best == nullptr) return std::nullopt;
  WakeStatus out;
  out.due_at_ms = best->due_at_ms;
  out.schedule_id = best->schedule_id;
  if (const Schedule* s = find_schedule_locked(best->schedule_id); s != nullptr) {
    out.repeat = s->repeat;
    out.repeat_minute_of_day = s->repeat_minute_of_day;
    out.repeat_weekdays = s->repeat_weekdays;
    out.repeat_remaining = s->repeat_remaining;
  }
  return out;
}

std::optional<std::pair<int64_t, std::string>> SchedulerApp::wake_info() {
  const auto status = wake_status();
  if (!status.has_value()) return std::nullopt;
  return std::make_pair(status->due_at_ms, status->schedule_id);
}

int SchedulerApp::armed_wake_count() {
  std::lock_guard<std::mutex> lock(mutex_);
  return static_cast<int>(wakes_.size());
}

uint64_t SchedulerApp::revision() {
  std::lock_guard<std::mutex> lock(mutex_);
  return revision_;
}

bool SchedulerApp::retry_wake_arm(const Schedule& entry) {
  int64_t handle = 0;
  try {
    handle = power::arm_wake_timer(entry.due_at_ms);
  } catch (const std::exception&) {
    return false;  // 无唤醒权限等：保持「待执行」，下一拍重试
  }
  bool committed = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    Schedule* cur = find_schedule_locked(entry.id);
    // 布防与提交之间没有持锁：GUI 线程可能刚好删了这一条、或（唤醒页）把它改成了别的时刻。
    // 不校验就会给一条已经不需要定时器的计划补上句柄，而那个句柄再没有任何人释放。
    if (cur != nullptr && (cur->status == Status::Armed || cur->status == Status::Scheduled) &&
        cur->due_at_ms == entry.due_at_ms && find_wake_timer_locked(entry.id) == nullptr) {
      wakes_.push_back(WakeTimer{handle, entry.due_at_ms, entry.id});
      cur->status = Status::Armed;
      ++revision_;
      committed = true;
    }
  }
  if (!committed) power::release_wake_timer(handle);
  return committed;
}

bool SchedulerApp::advance_repeating_wake(const Schedule& entry, int64_t now) {
  // 3.14.0：先问「还有没有下一条」。次数用尽的最后一条（remaining == 1）同样会响一次，
  // 响完在这里收链；Weekly 掩码被改空也归到这条路（排不出下一次 = 链结束）。
  const auto next_spec = wake_repeat::next_spec_after_fire(entry.repeat_spec());
  if (!next_spec.has_value()) return end_repeating_wake(entry, now);
  const auto due = wake_repeat::next_due(*next_spec, now, power::local_offset_ms());
  if (!due.has_value()) return end_repeating_wake(entry, now);  // 理论上不可达（见 kMaxLookaheadDays）

  // 先布防新的、成功之后再撤旧的：布防失败（例如无唤醒权限）时旧句柄还在，
  // 下一拍 tick 仍会以同一判据重试；反过来「先撤后布」会让一次瞬时失败把整条日程静默掐断。
  // id 在布防之前取（哪怕随后布防失败，也只是浪费一个序号）：句柄一旦拿到就必须有唯一的
  // 释放路径，不能让它卡在任何可能抛异常的调用后面。
  const std::string new_id = next_id();
  int64_t handle = 0;
  try {
    handle = power::arm_wake_timer(*due);
  } catch (const std::exception&) {
    return false;
  }

  std::optional<WakeTimer> old;
  bool committed = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    // 校验「这期间没人动过」：布防与提交之间没有持锁，GUI 线程可能刚好删了这条计划
    //（撤销 / 计划页删除都会改写它的状态与 repeat）。不校验就会把用户刚删掉的日程重新排
    // 出来，而刚拿到的句柄也再没有任何人释放。
    Schedule* cur = find_schedule_locked(entry.id);
    const bool unchanged = cur != nullptr &&
                           (cur->status == Status::Armed || cur->status == Status::Scheduled) &&
                           same_repeat(*cur, entry);
    if (unchanged) {
      old = take_wake_timer_locked(entry.id);
      cur->status = Status::Fired;
      // 新条目沿用旧条目的标签（计划页里前后是同一条日程的用户视角），但重复设置取自
      // next_spec：它是**递减过次数**的那一份，直接拷 cur 会把剩余次数永远停在同一值。
      Schedule next = *cur;  // 必须在 push_back 之前拷贝：push_back 可能让 cur 失效
      next.id = new_id;
      next.due_at_ms = *due;
      next.status = Status::Armed;
      next.created_at_ms = now;
      next.reminded = false;
      next.repeat = next_spec->mode;
      next.repeat_minute_of_day = wake_repeat::normalize_minute_of_day(next_spec->minute_of_day);
      next.repeat_weekdays = wake_repeat::normalize_weekdays(next_spec->weekdays);
      next.repeat_remaining = next_spec->remaining;
      schedules_.push_back(std::move(next));
      wakes_.push_back(WakeTimer{handle, *due, new_id});
      ++revision_;
      committed = true;
    }
  }
  if (!committed) {
    power::release_wake_timer(handle);  // 没提交：这次多布的定时器必须立刻交还
    return false;
  }
  if (old.has_value()) power::release_wake_timer(old->handle);
  return true;
}

bool SchedulerApp::advance_repeating_plan(const Schedule& entry, int64_t now) {
  // 与 advance_repeating_wake 同一套：先问「还有没有下一条」，没有就收链（次数用尽 /
  // Weekly 掩码被改空）。休眠 / 睡眠没有句柄要释放，收链只是把重复语义清掉。
  const auto next_spec = wake_repeat::next_spec_after_fire(entry.repeat_spec());
  if (!next_spec.has_value()) return end_repeating_plan(entry, now);
  const auto due = wake_repeat::next_due(*next_spec, now, power::local_offset_ms());
  if (!due.has_value()) return end_repeating_plan(entry, now);  // 理论上不可达

  // id 必须在**锁外**取：next_id() 自己会抢 mutex_（std::mutex 非递归，持锁调用即死锁）。
  const std::string new_id = next_id();

  std::lock_guard<std::mutex> lock(mutex_);
  // 校验「这期间没人动过」：取 id 与提交之间没有持锁，GUI 线程可能刚好撤销 / 删除这一条
  //（那会把它改成 Cancelled 并把重复语义清成 Once）。不校验就会把用户刚删掉的日程排回来。
  Schedule* cur = find_schedule_locked(entry.id);
  if (cur == nullptr || cur->status != Status::Fired || !same_repeat(*cur, entry)) {
    return false;
  }
  // 睡眠 / 休眠不需要句柄：只是把下一条挂进计划表，到点由 tick 第 2) 步执行。
  // 标签沿用旧条目（计划页里前后是同一条日程的用户视角），重复设置取 next_spec（次数已递减）；
  // reminded 必须清回 false，否则下一条永远不再播报「执行前提醒」。
  Schedule next = *cur;  // 必须在 push_back 之前拷贝：push_back 可能让 cur 失效
  next.id = new_id;
  next.due_at_ms = *due;
  next.status = Status::Scheduled;
  next.created_at_ms = now;
  next.reminded = false;
  next.repeat = next_spec->mode;
  next.repeat_minute_of_day = wake_repeat::normalize_minute_of_day(next_spec->minute_of_day);
  next.repeat_weekdays = wake_repeat::normalize_weekdays(next_spec->weekdays);
  next.repeat_remaining = next_spec->remaining;
  schedules_.push_back(std::move(next));
  ++revision_;
  return true;
}

bool SchedulerApp::end_repeating_wake(const Schedule& entry, int64_t now) {
  (void)now;
  std::optional<WakeTimer> taken;
  bool hit = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    Schedule* cur = find_schedule_locked(entry.id);
    // 与续排同一套校验：这期间被撤销 / 删除 / 改过设置的条目什么都不要动
    //（尤其不能把用户刚设置好的重复语义清掉）。
    if (cur != nullptr && (cur->status == Status::Armed || cur->status == Status::Scheduled) &&
        same_repeat(*cur, entry)) {
      cur->status = Status::Fired;
      clear_repeat_locked(*cur);
      taken = take_wake_timer_locked(entry.id);
      ++revision_;
      hit = true;
    }
  }
  // 句柄的唯一释放路径（power::release_wake_timer），且必须在锁外调用。
  if (taken.has_value()) power::release_wake_timer(taken->handle);
  return hit;
}

bool SchedulerApp::end_repeating_plan(const Schedule& entry, int64_t now) {
  (void)now;
  std::lock_guard<std::mutex> lock(mutex_);
  Schedule* cur = find_schedule_locked(entry.id);
  // tick 第 2) 步已经把它标成 Fired 了，因此这里的状态判据是 Fired（不是 Scheduled）。
  if (cur == nullptr || cur->status != Status::Fired || !same_repeat(*cur, entry)) return false;
  clear_repeat_locked(*cur);
  ++revision_;
  return true;
}

SchedulerApp::RestoreResult SchedulerApp::restore_plans(std::vector<Schedule> plans) {
  const int64_t now = power::now_epoch_ms();
  RestoreResult res;
  res.total = static_cast<int>(plans.size());

  // id 生成器对齐：先把序号推进到「已用过的最大值 + 1」，避免恢复出来的条目与之后新建的撞 id。
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& p : plans) {
      if (const auto seq = parse_seq(p.id); seq.has_value() && *seq + 1 > seq_) seq_ = *seq + 1;
    }
  }

  for (auto& p : plans) {
    // id 撞车 / 非法（手改坏的存储文件）：重新分配。必须赶在布防之前定下最终 id ——
    // 定时器条目引用的就是它。
    bool reassign = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      reassign = p.id.empty() || find_schedule_locked(p.id) != nullptr;
    }
    if (reassign) p.id = next_id();

    int64_t handle = 0;
    const bool pending = (p.status == Status::Armed || p.status == Status::Scheduled);
    if (!pending) {
      // 已执行 / 已取消：原样保留作历史（计划页要能看到「已执行 / 已取消」）。
    } else if (p.due_at_ms <= now && wake_repeat::is_repeating(p.repeat_spec())) {
      // 进程不在场时错过了重复日程的这一响：同样**绝不补执行电源动作**，但必须按重复日程
      // 把到期时刻顺延到下一次 —— 只记「已执行」不重排的话，用户设的「每天 22:00」在
      // 下次开机后就静默失效了（下一次开机又只会再记一笔已执行）。
      // 3.14.0：顺延时**不递减剩余次数**。电源动作根本没执行过，把这一响计入「重复 5 次」
      // 会让用户少得到一次真实唤醒 / 睡眠。
      const auto due = wake_repeat::next_due(p.repeat_spec(), now, power::local_offset_ms());
      if (!due.has_value()) {
        p.status = Status::Fired;  // 理论上不可达，兜底与一次性条目同款惰性历史
        ++res.expired;
      } else if (p.action != Action::Wake) {
        p.due_at_ms = *due;
        p.status = Status::Scheduled;  // 到点由 tick 第 2) 步执行，无需句柄
        ++res.rearmed;
      } else {
        // 唤醒：顺延并重新布防；失败退回「待执行」，tick 每拍会走补位重试。
        p.due_at_ms = *due;
        try {
          handle = power::arm_wake_timer(p.due_at_ms);
          p.status = Status::Armed;
          ++res.armed;
          ++res.rearmed;
        } catch (const std::exception&) {
          p.status = Status::Scheduled;
          ++res.arm_failed;
        }
      }
    } else if (p.due_at_ms <= now) {
      // 进程不在场时已经错过：只记账为「已执行」，**绝不补执行电源动作** ——
      // 否则重启瞬间就会突然休眠。唤醒同理：闹钟没响过就是没响过。
      //
      // 这里**不**改记「未按时唤醒」：进程不在场时「机器有没有被叫醒」无从得知 ——
      // RTC 唤醒任务本来就登记在任务计划程序里，程序没开着机器照样能被叫醒，
      // 「已执行」在这里并不是假话。真正能判定「到点没醒」的是**本进程亲眼看见**的
      // 那一次（tick 里 0) 步的冻结判定）。
      p.status = Status::Fired;
      ++res.expired;
    } else if (p.action != Action::Wake) {
      // 休眠 / 睡眠计划：重启后仍按其到期时间执行（tick 第 2) 步）。
      p.status = Status::Scheduled;
    } else {
      try {
        handle = power::arm_wake_timer(p.due_at_ms);
        p.status = Status::Armed;
        ++res.armed;
      } catch (const std::exception&) {
        // 无唤醒权限等：降级为「待执行」。唤醒页会显示「尚未布防」，
        // 且 tick 每拍都会走 retry_wake_arm 补位（恢复一次失败不该让日程永久失效）。
        p.status = Status::Scheduled;
        ++res.arm_failed;
      }
    }

    std::lock_guard<std::mutex> lock(mutex_);
    schedules_.push_back(p);
    if (handle != 0) wakes_.push_back(WakeTimer{handle, p.due_at_ms, p.id});
    ++revision_;
    if (p.status == Status::Scheduled || p.status == Status::Armed) notify_new_schedule_locked(now);
  }
  return res;
}

std::vector<ScheduleOut> SchedulerApp::snapshot() {
  const int64_t offset = power::local_offset_ms();
  const int64_t now = power::now_epoch_ms();
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<ScheduleOut> list;
  list.reserve(schedules_.size());
  // 逆序拷贝：后面的条目创建得更晚，因此「同毫秒并列」时新的那个天然排在前（见下面的
  // stable_sort —— 用 id 做 tie-break 不可行，"s10" 的词典序反而小于 "s9"）。
  for (auto it = schedules_.rbegin(); it != schedules_.rend(); ++it) {
    const Schedule& s = *it;
    ScheduleOut out;
    out.id = s.id;
    out.action = action_str(s.action);
    out.label = s.label;
    out.due_at_ms = s.due_at_ms;
    out.due_at_local = timeutil::fmt_local(s.due_at_ms, offset);
    out.status = status_str(s.status);
    out.created_at_ms = s.created_at_ms;
    out.created_at_local = timeutil::fmt_local(s.created_at_ms, offset);
    out.repeat = wake_repeat::to_str(s.repeat);
    out.repeat_minute_of_day = s.repeat_minute_of_day;
    out.repeat_weekdays = s.repeat_weekdays;
    out.repeat_remaining = s.repeat_remaining;
    if (s.status == Status::Scheduled || s.status == Status::Armed) {
      const int64_t rem = (s.due_at_ms - now) / 1000;
      out.seconds_remaining = rem > 0 ? rem : 0;
    }
    list.push_back(std::move(out));
  }
  // 计划页按**创建时间倒序**：新建的计划排在最前，已结束的历史同样按此排列。
  std::stable_sort(list.begin(), list.end(), [](const ScheduleOut& a, const ScheduleOut& b) {
    return a.created_at_ms > b.created_at_ms;
  });
  return list;
}

std::optional<int64_t> SchedulerApp::keep_awake_until_ms() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!keep_awake_.active) return std::nullopt;
  return keep_awake_.until_ms;
}

bool SchedulerApp::keep_awake_active() {
  std::lock_guard<std::mutex> lock(mutex_);
  return wake_keepawake::is_active(keep_awake_, power::now_epoch_ms());
}

void SchedulerApp::request_end_keep_awake() {
  std::lock_guard lock(mutex_);
  end_keep_awake_requested_ = true;
  tick_cv_.notify_one();
}

bool SchedulerApp::end_keep_awake_and_wait(int64_t timeout_ms) {
  if (!keep_awake_active() && !power::keep_awake_requested()) return true;
  request_end_keep_awake();
  // 等调度线程在下一拍（≤500ms）把窗口清掉、ES_SYSTEM_REQUIRED 撤下来。
  // 不等就休眠的话，SetSuspendState 会被系统拒绝（机器根本睡不下去）—— 这正是
  // 2026-12-19 实机里「立即休眠点了没反应」的原因。
  const int64_t deadline = power::now_epoch_ms() + timeout_ms;
  while (power::now_epoch_ms() < deadline) {
    // 两件事都要确认：窗口状态清了、内核的 ES_SYSTEM_REQUIRED 也撤了。
    if (!keep_awake_active() && !power::keep_awake_requested()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return !keep_awake_active() && !power::keep_awake_requested();
}

std::vector<Notice> SchedulerApp::take_notices() {
  std::lock_guard<std::mutex> lock(mutex_);
  // swap 而不是拷贝 + clear：leave 出去让调用方接管，锁内不做任何分配/深拷贝（Notice 含 string）。
  std::vector<Notice> out;
  out.swap(notices_);
  return out;
}

void SchedulerApp::notify_new_schedule_locked(int64_t now) {
  // 从第一条新工作开始计时，既排除主动空闲，也能识别布防后抢在下一拍之前发生的休眠。
  if (last_tick_ms_ == 0) last_tick_ms_ = now;
  tick_cv_.notify_one();
}

bool SchedulerApp::wait_for_next_tick(std::stop_token stop) {
  std::unique_lock lock(mutex_);
  // 到期、撤销之后还可能要回收句柄、注销 RTC 任务或撤下保持清醒请求。
  // 只要还有工作，就保留原来的 500ms 上限，及时观察系统校时、睡眠恢复和设置变化。
  const auto has_work = [this] {
    return end_keep_awake_requested_ || keep_awake_.active || !wakes_.empty() ||
           !rtc_armed_.empty() ||
           std::any_of(schedules_.rbegin(), schedules_.rend(), [](const Schedule& s) {
             return s.status == Status::Scheduled || s.status == Status::Armed;
           });
  };
  if (has_work()) {
    tick_cv_.wait_for(lock, stop, std::chrono::milliseconds(500),
                      [this] { return end_keep_awake_requested_; });
  } else {
    // 主动空闲的时间不属于机器被冻结的空档。
    last_tick_ms_ = 0;
    tick_cv_.wait(lock, stop, has_work);
  }
  return !stop.stop_requested();
}

void SchedulerApp::tick() {
  const int64_t now = power::now_epoch_ms();

  // 上一拍到这一拍之间的空档：远大于拍间隔就说明进程被冻结过（机器睡着 / 休眠）。
  // 「到点那一刻是否落在空档里」= 到点时机器在不在睡 —— 这是判定「闹钟响过」到底
  // 算不算「真的醒过来了」的唯一依据（见 wake_outcome.h）。
  int64_t prev_tick;
  {
    std::lock_guard lock(mutex_);
    prev_tick = std::exchange(last_tick_ms_, now);
  }

  // 0) 冻结判定：两拍之间进程被冻结过 = 机器睡着 / 休眠过。到期那一刻落在空档里的
  //    唤醒计划，在这一拍（≈ 机器真正醒来的时刻）判定这一次到底算不算成功：
  //    按时醒 → 已执行；晚了 → 未按时唤醒。
  //
  //    为什么必须在这里判：用户态定时器「响过」不等于机器醒过来了 —— 休眠时它根本唤不醒
  //    机器（wake_outcome.h）。2026-12-19 实机：机器带着 10:00 的唤醒计划进入休眠，
  //    到点时定时器照样响，机器却一直睡到 10:04:40 才被用户手动唤醒，而计划却被记成
  //    「已执行」—— 用户看到的就是「显示执行成功，机器却没醒」。
  //
  //    空档阈值取 5s：调度线程每 500ms 一拍，5s 的空档只可能是被冻结。误判也无害 ——
  //    机器其实醒着时，到期与醒来相差几秒，仍在容差内，判成「已执行」。
  if (prev_tick != 0 && now - prev_tick > kFreezeGapMs) {
    std::vector<Notice> late_notices;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      for (Schedule& s : schedules_) {
        if (s.action != Action::Wake) continue;
        if (s.status != Status::Armed) continue;
        if (s.due_at_ms <= prev_tick || s.due_at_ms > now) continue;  // 不在空档里
        const bool late =
            wake_outcome::judge(true, s.due_at_ms, now, wake_outcome::kDefaultGraceMs) ==
            wake_outcome::Result::Late;
        // 重复日程不在这里改状态：0.5) 步还要给它续排下一次（状态改了链条就断了），
        // 只投递一条通知告诉用户「这一次晚了」。
        if (!wake_repeat::is_repeating(s.repeat_spec())) {
          s.status = late ? Status::LateFired : Status::Fired;
          ++revision_;
        }
        if (!late) continue;
        Notice n;
        n.kind = Notice::Kind::WakeLate;
        n.action = Action::Wake;
        n.schedule_id = s.id;
        n.label = s.label;
        n.due_at_ms = s.due_at_ms;
        n.late_ms = wake_outcome::late_ms(true, s.due_at_ms, now);
        late_notices.push_back(std::move(n));
      }
    }
    for (const Notice& n : late_notices) {
      std::lock_guard<std::mutex> lock(mutex_);
      push_notice_locked(notices_, n);
    }
  }

  // 0) 把任务计划程序里的「RTC 唤醒任务」与计划表对齐（注册 / 注销 / 清理残留）。
  //    放在最前面：休眠动作（第 2) 步）之前必须先把 RTC 闹钟登记好 —— 顺序反了就会出现
  //    「机器已经断电，闹钟才刚登记」的窗口。
  sync_rtc_tasks(now);

  // 0) 「唤醒后保持清醒」：任一 RTC 定时器到点且已触发 → 进入窗口；到期由同一线程清除请求。
  //    判定必须放在下面第 0.5) / 3) 步之前 —— 句柄一旦被换掉或被回收，「闹钟响过」这个事实
  //    就查不到了，窗口永远起不来。
  //    判定与副作用分开：signaled 是廉价查询，留在锁内（与句柄的生命周期判定同一把锁，
  //    避免对「刚被撤销的句柄」调用 WaitForSingleObject）；SetThreadExecutionState 是内核
  //    调用、UI 每帧也要抢同一把锁，放到锁外。
  {
    wake_keepawake::Tick act = wake_keepawake::Tick::None;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      bool fired = false;
      // 不 break：同一拍里可能有多个句柄同时到点，每个都要置 fired_reported —— 第 0.5) 步
      // 的续排判据读的就是这个持久标记，漏标的那条要等下一拍才能续排。
      for (auto& w : wakes_) {
        if (w.fired_reported) continue;  // 同一个句柄只上报一次（见 WakeTimer::fired_reported）
        if (now >= w.due_at_ms && power::wake_timer_signaled(w.handle)) {
          w.fired_reported = true;
          fired = true;
        }
      }
      act = wake_keepawake::evaluate(fired, wake_keepawake::default_minutes(), now, keep_awake_);
    }
    if (act == wake_keepawake::Tick::Start) {
      power::set_keep_awake(true);
    } else if (act == wake_keepawake::Tick::Stop) {
      power::set_keep_awake(false);
    }
  }

  // 0.2) 高温守卫的「强制结束保持清醒」请求：清窗口 + 撤下执行状态请求，**都在本线程**完成。
  //
  //   位置在 0) 之后是硬要求：同一拍里若 RTC 定时器刚好触发，得先让 evaluate 消费掉这次
  //   触发，再清窗口；反过来的话「守卫刚触发休眠，保持清醒又被同一次触发重新启动」。
  //
  //   撤请求必须由本线程做：SetThreadExecutionState 是按线程生效的，
  //   ES_SYSTEM_REQUIRED 挂在调度线程上，别的线程清不掉它（见 request_end_keep_awake）。
  bool end_requested = false;
  {
    std::lock_guard lock(mutex_);
    end_requested = std::exchange(end_keep_awake_requested_, false);
    if (end_requested) keep_awake_ = wake_keepawake::Window{};
  }
  if (end_requested) power::set_keep_awake(false);

  // 0.5) 唤醒定时器的补位与重复日程续排。三类条目会走到这里：
  //      · 没有定时器、到期时刻还在未来 → 补位重试（进程重启恢复 / 上一次布防失败）；
  //      · 没有定时器、到期时刻已过且是重复日程 → 进程不在场时错过了这一响，直接翻页排下一次；
  //      · 有定时器、已 signaled 且是重复日程 → 正常到点续排。
  //      位置有一条硬约束：必须在 3) 之前 —— 3) 会在 due + 60s 回收到期句柄，
  //      重复链等到那时就没得续了。内核调用（arm/release）全部在锁外。
  {
    std::vector<Schedule> retry;
    std::vector<Schedule> advance;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      for (const auto& s : schedules_) {
        if (s.action != Action::Wake) continue;
        if (s.status != Status::Armed && s.status != Status::Scheduled) continue;
        const WakeTimer* timer = find_wake_timer_locked(s.id);
        const bool timer_present = timer != nullptr;
        // 「这个句柄已经响过」只认第 0) 步落下的 fired_reported，**不要**在这里重新查
        // wake_timer_signaled：定时器 signaling 相对 due 有毫秒级滞后，同一拍里第 0) 步可能
        // 先查到「还没响」，而这里再查已经变成「响过」。那样续排会在保持清醒判定还没消费到
        // 这次触发时就换掉句柄，窗口永远起不来（CI Debug 上偶发、本地难复现的症状）。
        // fired_reported 一旦置位就代表「响过」这一事实，直到 3) 回收句柄为止。
        const bool fired = timer_present && timer->fired_reported;
        const bool repeating = wake_repeat::is_repeating(s.repeat_spec());
        if (repeating) {
          // 续排判据与单测共用同一份纯逻辑（wake_repeat::should_rearm）：
          // 「已布防但还没响」必须排除，否则刚点完布防剩余时间就多了一整个周期。
          // 次数用尽的最后一条同样会走到这里（判据不看次数），收链在 advance/end 里分派。
          if (!wake_repeat::should_rearm(s.repeat_spec(), timer_present, fired)) continue;
          // 没有定时器且到期时刻还在未来 = 进程重启恢复 / 上一次布防失败 → 就地补位，
          // 不新开一条（否则计划页会多出一条从未响过的「已执行」记录）。
          // 其余情况（到点续排、或进程不在场时先错过了这一响）都走「翻页排下一次」。
          if (!timer_present && s.due_at_ms > now) {
            retry.push_back(s);
          } else {
            advance.push_back(s);
          }
        } else if (!timer_present && s.due_at_ms > now) {
          // 一次性唤醒的定时器丢了（句柄随进程退出失效）：尽力补回（restore_plans 失败后的重试）。
          retry.push_back(s);
        }
      }
    }
    for (const auto& s : retry) retry_wake_arm(s);
    for (const auto& s : advance) advance_repeating_wake(s, now);
  }

  // 1) 「执行前提醒」：进入提前量窗口的休眠/睡眠计划各投递一次 Remind 事件。
  //    每个计划只提醒一次（Schedule::reminded），否则提前量窗口内有几十拍 tick，
  //    会把同一件事重复播报几十遍、并把后面真正的提醒顶掉。
  //    提前量的生效值来自 power_remind 的进程级原子量（设置页写、本线程无锁读）。
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& s : schedules_) {
      if (s.status != Status::Scheduled || s.action == Action::Wake) continue;
      if (!power_remind::should_remind(power_remind::remind_enabled(),
                                       power_remind::remind_lead_sec(), s.due_at_ms, now,
                                       s.reminded)) {
        continue;
      }
      s.reminded = true;
      Notice n;
      n.kind = Notice::Kind::Remind;
      n.action = s.action;
      n.schedule_id = s.id;
      n.label = s.label;
      n.due_at_ms = s.due_at_ms;
      push_notice_locked(notices_, n);
    }
  }

  // 2) 收集到期的休眠/睡眠任务（先改状态再执行，休眠后状态已落定）。
  //    唤醒计划不在此执行（RTC 已布防），连「即将执行」都不该播报 —— 它是**不会被电源动作
  //    带走**的一类，走 0.5) 的补位/续排路径。
  std::vector<Notice> to_fire;
  std::vector<Schedule> to_advance;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& s : schedules_) {
      if (s.action == Action::Wake) continue;
      if (s.status == Status::Scheduled && s.due_at_ms <= now) {
        s.status = Status::Fired;
        ++revision_;
        // 重复的休眠 / 睡眠计划：这一响执行之后必须把下一次排上（见下面的续排循环）。
        // 次数用尽的最后一条也在这里被收进 to_advance：它在 advance/end 里走收链分支。
        if (wake_repeat::is_repeating(s.repeat_spec())) to_advance.push_back(s);
        Notice n;
        n.kind = Notice::Kind::Executing;
        n.action = s.action;
        n.schedule_id = s.id;
        n.label = s.label;
        n.due_at_ms = s.due_at_ms;
        to_fire.push_back(std::move(n));
      }
    }
  }
  // 续排必须夹在这里：第 2) 步刚把该条标记为已执行，而下面的循环会真的把机器挂起 ——
  // 挂起期间没有 tick，拖到醒来再排就等于「每天 22:00」只有第一次生效。
  // 落盘（gui/plan_host 的 2s 防抖）跟着修订号走，醒来后会补写进 plans.json。
  for (const auto& s : to_advance) advance_repeating_plan(s, now);
  for (const Notice& n : to_fire) {
    // 先播报再断电：电源动作一进去系统就挂起了，之后推的通知要等唤醒才看得到
    // （与 commands::execute_power_action 同一策略）。
    {
      std::lock_guard<std::mutex> lock(mutex_);
      push_notice_locked(notices_, n);
    }
    // 调试干跑（--debug-no-suspend）：只走到播报为止，绝不真的挂起系统。
    if (power_remind::dry_run()) continue;
    // 休眠 / 睡眠前**必须先撤下「保持清醒」窗口**：ES_SYSTEM_REQUIRED 挂在调度线程上，
    // 不撤掉的话这一觉根本睡不着（系统会拒绝挂起）。窗口只该拦「空闲自动」睡眠，
    // 计划到点休眠是明确意图，必须放行（见 power.h 的约定）。
    {
      std::lock_guard<std::mutex> lock(mutex_);
      keep_awake_ = wake_keepawake::Window{};
    }
    power::set_keep_awake(false);
    if (n.action == Action::Hibernate) {
      power::hibernate();
    } else {
      power::sleep();
    }
  }

  // 3) 回收到期的 RTC 唤醒句柄（机器已被唤醒后走到这里）。
  //    重复日程在 0.5) 已经换过句柄；这里剩下的多是「一次性计划」与「续排一直失败」的条目。
  //    续排一直失败时把条目留在**待执行**（而不是已执行）—— 下一拍还会走 0.5) 的 advance
  //    分支继续重试，否则一次长时间的无权限会把整条日程静默掐断。
  std::vector<int64_t> expired_handles;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = wakes_.begin(); it != wakes_.end();) {
      if (it->due_at_ms + 60000 < now) {
        expired_handles.push_back(it->handle);
        if (Schedule* s = find_schedule_locked(it->schedule_id); s != nullptr &&
            s->status == Status::Armed) {
          // 重复条目退回「待执行」等下一拍续排；次数用尽的那些已在 0.5) 收链，
          // 不会出现在这里（收链时句柄已被摘走）。
          s->status = wake_repeat::is_repeating(s->repeat_spec()) ? Status::Scheduled
                                                                  : Status::Fired;
          ++revision_;
        }
        it = wakes_.erase(it);
      } else {
        ++it;
      }
    }
  }
  for (int64_t handle : expired_handles) power::release_wake_timer(handle);
}

}  // namespace scheduler
