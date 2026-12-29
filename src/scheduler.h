// 计划调度器：倒计时 / 定点两种触发方式，休眠 / 睡眠 / 唤醒三种动作。
// 唤醒动作在「创建时」立即布防 RTC 定时器（进程冻结后调度线程不再运行，
// 必须由固件唤醒）；休眠动作到点后由调度线程执行。
//
// 3.10.0 起唤醒定时器**多条并存**（3.9.x 是单槽位「新布防替换旧布防」）：
//   · wakes_ 与 status == Armed 的唤醒条目一一对应，撤销按条生效（cancel_schedule）；
//     cancel_wake() 才是「撤销全部」，返回撤销条数；
//   · 重复日程（每天 / 工作日）由**每一条计划自己**携带（Schedule::repeat /
//     repeat_minute_of_day），不再有进程级「当前重复日程」原子量 —— 那条全局单条语义
//     正是「新建一个唤醒就把旧的顶掉」的根源，多定时器并存后它无法表达「两条链」；
//   · 计划集合可由 gui/plan_host 持久化到 plans.json，启动时经 restore_plans() 恢复
//     （未来到期的唤醒计划尽力重新布防，丢句柄的历史条目只作为记录）。
//
// 3.9.1 起调度 tick 还负责「唤醒后保持清醒」窗口的判定（见 wake_keepawake.h）：
// 定时唤醒到点后一段时间内阻止系统因空闲自动睡回去。
// 3.9.2 起 tick 还会把「计划进入提前量窗口」与「即将执行电源动作」两类事件投递给 UI
// （见 Notice / take_notices），让以前完全没有提示的定时断电路径也能提醒用户。
//
// 3.14.0 起重复日程升级为 wake_repeat::Spec（模式 + 定点分钟 + 周几掩码 + 剩余次数），
// 于是「计划中心」能用同一套语义同时驱动电源计划与软件计划：
//   · Schedule 增 repeat_weekdays（Weekly 的周几掩码）与 repeat_remaining（0 = 不限）；
//     mark_wake_repeating 增 Spec 重载，旧三参重载保留给唤醒页；
//   · 续排（advance_repeating_wake / advance_repeating_plan）一律先问
//     wake_repeat::next_spec_after_fire「还有没有下一条」：没有就**收链**（该条转已执行、
//     重复语义清回 Once、若有 RTC 句柄则释放），不再排新条目。次数用尽的最后一条因此
//     仍会照常响一次，只是响完不再续 —— 判据只有这一处，不要在别处再数次数。
//   · 启动恢复顺延错过的重复条目时**不消耗次数**：电源动作根本没执行过，把没发生的一响
//     计入「重复 5 次」会让用户少得到一次真实唤醒。
// 对应 Rust 版 scheduler.rs 的 App。
#pragma once

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <utility>
#include <vector>

#include "wake_keepawake.h"
#include "wake_repeat.h"

namespace scheduler {

enum class Action { Hibernate, Sleep, Wake };

const char* action_str(Action a);
std::optional<Action> action_parse(const std::string& s);

// 计划状态。
//
// LateFired（3.38.0）：到点时机器在睡，醒来时已经晚了 —— 与 Fired 分开，界面显示
// 「未按时唤醒」而不是「已执行」。用户态定时器「响过」不等于机器真的醒过来了
// （休眠时它根本唤不醒机器，见 wake_outcome.h）。
enum class Status { Scheduled, Armed, Fired, LateFired, Cancelled };

const char* status_str(Status s);
// 由持久化里的字符串还原状态（plan_host 恢复计划时用）。无法识别返回 nullopt，
// 调用方按「惰性历史」处理，绝不猜一个会被执行的默认值。
std::optional<Status> status_parse(const std::string& s);

struct Schedule {
  std::string id;
  Action action = Action::Sleep;
  std::string label;
  int64_t due_at_ms = 0;
  Status status = Status::Scheduled;
  int64_t created_at_ms = 0;
  // 是否已经发过「执行前提醒」。同一计划只提醒一次（提前量窗口内有几十拍 tick，
  // 不置位就是每秒一条通知，把后面的提醒全刷掉）。不参与对外 JSON。
  bool reminded = false;
  // 该条目的重复日程（Once = 普通一次性计划）。3.10.0 起重复语义**由单条计划承载**，
  // 3.13.0 起对任意动作通用，续排出来的新条目沿用它：
  //   · 唤醒     → tick 第 0.5) 步续排下一次并接替 RTC 句柄（advance_repeating_wake）；
  //   · 休眠/睡眠 → 执行后由 tick 第 2) 步排下一条待执行条目（advance_repeating_plan，无句柄）。
  wake_repeat::Repeat repeat = wake_repeat::Repeat::Once;
  // repeat != Once 时的定点分钟数（HH*60+MM）。next_due 的唯一真源，与 UI 选择器无关。
  int repeat_minute_of_day = 0;
  // 3.14.0：Weekly 模式的周几掩码（bit0 = 周日 … bit6 = 周六）。其余模式忽略它。
  uint8_t repeat_weekdays = 0;
  // 3.14.0：剩余触发次数。0 = 不限；n>0 = 还会触发 n 次（含已布防未触发的那一次）。
  // 续排时递减，减到 1 之后触发即收链（见 wake_repeat::next_spec_after_fire）。
  int repeat_remaining = 0;

  // 该条的重复日程（Spec 视图）。next_due / 续排判据 / 落盘只认它，
  // 别处不要再手工拼这四个字段 —— 少拼一个就是「Weekly 排出来变成每天」这类静默错。
  wake_repeat::Spec repeat_spec() const {
    wake_repeat::Spec spec;
    spec.mode = repeat;
    spec.minute_of_day = repeat_minute_of_day;
    spec.weekdays = repeat_weekdays;
    spec.remaining = repeat_remaining;
    return spec;
  }
};

// 调度器投递给 UI 的一次性事件。调度线程不碰 GUI（它连窗口句柄都不该知道），因此只往
// 队列里投递，由 UI 线程在 200ms 心跳里 take_notices() 排空后转成三条通道：
// 窗口内 Toast / 系统通知 / （主窗口未被用户看着时）置顶倒计时浮层。
struct Notice {
  enum class Kind {
    Remind,     // 计划进入提前量窗口：到点前 N 秒的那一次提醒
    Executing,  // 即将执行电源动作（紧接着就断电，只能尽力播报）
    WakeLate,   // 唤醒没按时：机器睡着时到点没醒（用户态定时器唤不醒休眠的机器）
    WakeArmFailed,  // RTC 唤醒任务没布上（任务计划程序注册失败）：休眠后可能醒不过来
  };
  Kind kind = Kind::Remind;
  Action action = Action::Sleep;
  std::string schedule_id;  // Remind 态用于「取消计划」；Executing 态一般用不到
  std::string label;        // 计划名（可为空）
  int64_t due_at_ms = 0;    // Remind 态：计划到期时刻（浮层要显示剩余秒数）
  int64_t late_ms = 0;      // 仅 WakeLate 态：比到期时刻晚了多少（文案用）
};

struct WakeTimer {
  int64_t handle = 0;
  int64_t due_at_ms = 0;
  std::string schedule_id;
  // 「闹钟响过」这件事是否已经上报给「保持清醒」判定。
  // 必须逐条记：arm_wake_timer 建的是**手动复位**定时器，一旦触发就一直是 signaled，
  // 而句柄要到 due + 60s 才回收。多定时器并存后，一个已经响过、尚未回收的旧句柄会让
  // 「本拍有定时器响过」恒为真 —— 那会让之后新建的定时器在到点前就启动保持清醒窗口，
  // 也会让窗口结束后立刻被重新启动（等于关不掉）。
  bool fired_reported = false;
};

// 最近一条已布防唤醒的完整信息。多定时器并存后 UI 的状态条需要「显示最近一条、
// 另标总条数」，重复徽章取的就是这里那条的 repeat（不能再从全局原子量取）。
struct WakeStatus {
  int64_t due_at_ms = 0;
  std::string schedule_id;
  wake_repeat::Repeat repeat = wake_repeat::Repeat::Once;
  int repeat_minute_of_day = 0;
  // 3.14.0：与 Schedule 同义的两个字段（唤醒页状态条的重复徽章要能显示「每周 一三五 09:00」
  // 与「剩余 N 次」）；spec() 是取用的唯一入口，别在页面里手工拼。
  uint8_t repeat_weekdays = 0;
  int repeat_remaining = 0;

  wake_repeat::Spec spec() const {
    wake_repeat::Spec s;
    s.mode = repeat;
    s.minute_of_day = repeat_minute_of_day;
    s.weekdays = repeat_weekdays;
    s.remaining = repeat_remaining;
    return s;
  }
};

// /api/status 与 /api/schedules 输出的计划快照（与 Rust 版 ScheduleOut 字段一致）。
struct ScheduleOut {
  std::string id;
  std::string action;
  std::string label;
  int64_t due_at_ms = 0;
  std::string due_at_local;
  std::string status;
  int64_t created_at_ms = 0;
  // 计划页「创建时间」列直接用（与 due_at_local 同源同格式），UI 不再自己拼日期。
  std::string created_at_local;
  // 重复方式："once" / "daily" / "weekdays" / "weekly"；对任意动作的计划都有意义。
  std::string repeat;
  int repeat_minute_of_day = 0;
  // 3.14.0：Weekly 的周几掩码与剩余次数（0 = 不限）。计划中心的列表描述直接用
  // wake_repeat::describe(repeat_spec()) 拼，不在这里再变形一次。
  uint8_t repeat_weekdays = 0;
  int repeat_remaining = 0;
  std::optional<int64_t> seconds_remaining;

  // 由快照还原 Spec（列表描述 / 计划中心聚合用，避免各处手工拼四个字段）。
  wake_repeat::Spec repeat_spec() const {
    wake_repeat::Spec spec;
    spec.mode = wake_repeat::parse(repeat);
    spec.minute_of_day = repeat_minute_of_day;
    spec.weekdays = repeat_weekdays;
    spec.remaining = repeat_remaining;
    return spec;
  }
};

// 共享状态 + 调度 API。所有公开方法线程安全。
class SchedulerApp {
 public:
  // RTC 唤醒任务的操作请求（注册 / 注销 / 清理残留）。
  //
  // 为什么要做成可替换的回调：注册动作要拉起 schtasks.exe（几百毫秒），必须放在调度
  // 线程上，不能占住 UI 线程；而单元测试**绝不能**在真机上留下真的计划任务，更不能
  // 删掉用户正在用的那些。传 nullptr 表示用默认实现（wake_rtc）；单测传空实现即可。
  struct RtcRequest {
    enum class Kind { Arm, Disarm, CleanupStale };
    Kind kind = Kind::Arm;
    std::string schedule_id;
    int64_t due_at_ms = 0;
    std::vector<std::string> live_ids;  // 仅 CleanupStale 用：仍然有效的唤醒计划 id
  };
  // 返回 true 表示成功（注册失败时调度器会撤掉记账并稍后重试）。
  using RtcHook = std::function<bool(const RtcRequest&)>;

  SchedulerApp(std::string listen, std::string token, RtcHook rtc_hook = nullptr);

  // 创建计划。唤醒计划立即布防 RTC —— **追加**一条，不撤销既有布防（多定时器并存）。
  // 失败抛 std::runtime_error。
  // 注意：唤醒计划的重复日程**不由本方法设置**（一律先按一次性布防），需要时由命令层在
  // 布防成功之后调 mark_wake_repeating() 打在**返回的那一条**上。
  Schedule create_schedule(Action action, int64_t due_at_ms, std::string label);

  // 给指定计划打上「重复日程」标记（每天 / 工作日 / 每周指定星期 + 可选次数）。返回是否命中。
  // 3.13.0 起对**任意动作**通用（休眠 / 睡眠 / 唤醒都能重复）：名字保留原名不动既有调用点，
  // 但语义已与动作无关 —— 续排判据只认这条记录上的重复日程，不再有全局生效态。
  // 唤醒的续排会重布 RTC，休眠 / 睡眠只排下一条待执行条目。
  // 3.14.0：Weekly 但一个星期都没勾时返回 false（**不落**这条设置）—— 放过它就会留下一条
  // 「永远不响」的计划：next_due 返回空，tick 每拍都以同一判据重试，用户看到的只是一份安静
  // 的假设置。remaining < 0 统一按 0（不限）处理。
  bool mark_wake_repeating(const std::string& id, const wake_repeat::Spec& spec);

  // 旧三参重载（唤醒页与既有调用点 / 单测）：不指定周几掩码与次数（前者按工作日兜底，
  // 后者不限）。语义与 3.13.0 逐字一致。
  bool mark_wake_repeating(const std::string& id, wake_repeat::Repeat mode, int minute_of_day);

  // 取消计划（按条）；若它持有 RTC 句柄则一并撤销。返回是否命中。
  // 「撤销」必须意味着之后不会再自动续排 —— 命中时把该条的 repeat 一并清成 Once，
  // 否则用户点完撤销，tick 还会把下一次布防回来（用户视角就是撤销没生效）。
  bool cancel_schedule(const std::string& id);

  // 撤销**全部**已布防的唤醒定时器（唤醒页「撤销全部唤醒」/ 主页「撤销唤醒」），
  // 返回撤销的条数（0 = 本来就没有布防）。计划条目保留为 cancelled 作为历史。
  int cancel_wake();

  // 撤销**全部**待执行的休眠计划（主页「撤销休眠」），返回撤销的条数（0 = 本来就没有）。
  // 只命中 Action::Hibernate 且仍为待执行 / 已布防的条目：睡眠与唤醒计划不受影响，
  // 已执行 / 已取消的历史保持原样。撤销时会清掉重复日程，避免 tick 把下一次休眠排回来。
  int cancel_hibernate();

  // 快照（供 /api/status、/api/schedules 与计划页）。**按创建时间倒序**：
  // 新建的计划排在最前，已结束的历史同样按此排列。
  std::vector<ScheduleOut> snapshot();

  // 最近一条（到期最早的）已布防唤醒信息：(due_at_ms, schedule_id)。
  std::optional<std::pair<int64_t, std::string>> wake_info();

  // 最近一条已布防唤醒的完整信息（含重复方式），供唤醒页状态条画重复徽章。
  std::optional<WakeStatus> wake_status();

  // 当前已布防唤醒条数（唤醒页「共 N 条」）。与 wakes_.size() 同义。
  int armed_wake_count();

  // 计划集合的修订号：任何增删改都会自增（含 tick 造成的「已执行」与重复续排）。
  // 供持久化宿主 O(1) 判断「要不要写盘」，比在每个命令点手工标脏更不容易漏。
  uint64_t revision();

  // 启动恢复（由 gui/plan_host 在读回 plans.json 后调用；幂等、自加锁，
  // 与已经跑起来的调度线程首拍并发也安全）：
  //   · 未来到期的唤醒计划尽力重新布防（RTC 句柄随进程退出失效，不重布防等于白存）；
  //   · 未来到期的休眠 / 睡眠计划保留待执行；
  //   · 已过期的**重复**条目按 next_due 顺延到下一次（错过的这一响不补执行）；
  //   · 其余已过期的待执行条目置为已执行，但**绝不补执行电源动作**（否则重启瞬间突然休眠）；
  //   · 已执行 / 已取消的条目原样保留作历史。
  struct RestoreResult {
    int total = 0;
    int armed = 0;       // 成功重新布防 RTC 的唤醒条数
    int arm_failed = 0;  // 布防失败（降级为待执行，界面显示「尚未布防」，tick 会持续重试）
    int expired = 0;     // 已过期、直接记账为已执行的条数
    int rearmed = 0;     // 已过期的重复条目里，按重复日程顺延到下一次的条数
  };
  RestoreResult restore_plans(std::vector<Schedule> plans);

  // 「唤醒后保持清醒」窗口的结束时刻（未激活时为 nullopt）。UI 线程只读，用于展示剩余时间。
  std::optional<int64_t> keep_awake_until_ms();

  // 保持清醒窗口**此刻**是否仍在生效（线程安全）。
  // 高温守卫的门控就是它：需求要求「仅在软件唤醒成功后的保持系统唤醒的时间段内启用」。
  bool keep_awake_active();

  // ── 强制结束保持清醒（高温守卫触发休眠前必须调用）──
  //
  // **只置标志，不直接落地**，真正的清除由调度线程在自己的 tick 里完成。
  //
  // 为什么不在这里直接调 set_keep_awake(false)：`SetThreadExecutionState` 是**按线程**
  // 生效的，而 `ES_SYSTEM_REQUIRED` 挂在**调度线程**上（power.cpp 的注释也写着
  // 「约定只由调度线程调用」）。UI 线程调 `SetThreadExecutionState(ES_CONTINUOUS)`
  // 清掉的是 UI 线程自己那条（本来就是空的）请求，调度线程那条依旧挂着，表现为
  // 「高温守卫触发了休眠，系统却照旧不睡」或「睡下去一瞬间又被顶回来」。
  // 这类错误只在「守卫恰好抢在窗口内触发」时偶发，是最难排查的形态之一，
  // 因此这里用标志把落地动作钉死在调度线程上。
  void request_end_keep_awake();

  // 结束保持清醒窗口，并**等它真的被清掉**（返回是否已清）。
  //
  // 用于「用户明确要求休眠 / 睡眠」：那个窗口只该拦「空闲自动」睡眠（power.h 的约定），
  // 显式休眠必须放行 —— 而 ES_SYSTEM_REQUIRED 挂在调度线程上，UI 线程清不掉它，只能
  // 置标志后等调度线程在下一拍（≤500ms）消费掉。不等它清掉就休眠，休眠会被系统拒绝
  // （2026-12-19 实机：窗口还剩十几分钟时点「立即休眠」，机器根本睡不下去）。
  bool end_keep_awake_and_wait(int64_t timeout_ms);

  // 排空「计划提醒 / 即将执行」事件队列（线程安全）。UI 线程调用；空队列返回空 vector。
  std::vector<Notice> take_notices();

  // 有工作时 500ms 一拍：到点标记 Fired 并执行休眠/睡眠；补位丢失的唤醒定时器 / 续排重复日程；
  // 回收到期 RTC 句柄。
  void tick();

  // 与 tick() 在同一个调度线程上交替调用。空闲时等新工作，停止时返回 false。
  bool wait_for_next_tick(std::stop_token stop);

  // 配置字段（只读由 API 层使用）。
  const std::string& token() const { return token_; }
  const std::string& listen() const { return listen_; }
  // 进程启动 epoch 毫秒（uptimeSec 计算用）。
  int64_t start_epoch_ms() const { return start_epoch_ms_; }

 private:
  std::string next_id();

  // 以下三个必须在持有 mutex_ 时调用。
  Schedule* find_schedule_locked(const std::string& id);
  WakeTimer* find_wake_timer_locked(const std::string& schedule_id);
  // 摘掉某条计划的定时器（**不释放句柄**，交调用方在锁外释放）。返回被摘下的那一份。
  std::optional<WakeTimer> take_wake_timer_locked(const std::string& schedule_id);

  // 重复唤醒到点后接着排下一次：布防新条目 → 提交（旧条目转「已执行」）→ 释放旧句柄。
  // 失败返回 false（旧句柄保持不动，下一拍以同一判据重试）。
  // 锁外调用：内部自己抢锁，且 arm_wake_timer 是内核调用。
  bool advance_repeating_wake(const Schedule& entry, int64_t now);

  // 重复的休眠 / 睡眠计划执行后接着排下一次：只往计划表里挂一条 status = Scheduled 的
  // 新条目（**不申请 RTC** —— 电源动作到点由 tick 直接执行，不需要闹钟句柄）。
  // 与 advance_repeating_wake 同一套两段式：锁外取 id，抢锁校验「这期间没人动过」后提交。
  // 必须在 tick 把该条标记为已执行**之后**、执行电源动作**之前**调用：挂起期间没有 tick，
  // 拖到醒来再排就等于「每天 22:00」只有第一次生效。
  bool advance_repeating_plan(const Schedule& entry, int64_t now);

  // 重复链到此结束（一次性之外的条目用完最后一次，或 Weekly 掩码被改空）：把该条收成
  // 「已执行」并把重复语义清回 Once（不清的话快照里会留下一条带「每天」徽章的已执行记录，
  // 看着像还会再响）。唤醒条目还持有 RTC 句柄，必须在锁外释放。
  // 与 advance_* 同一套「先校验这期间没人动过」的两段式。
  bool end_repeating_wake(const Schedule& entry, int64_t now);
  bool end_repeating_plan(const Schedule& entry, int64_t now);

  // 为「当前没有定时器」的唤醒计划补一次布防（进程重启恢复 / 上一次布防失败的重试）。
  // 成功时该条转为 Armed，失败返回 false。锁外调用。
  bool retry_wake_arm(const Schedule& entry);

  // 把任务计划程序里的「RTC 唤醒任务」与计划表对齐，并执行挂起的注册 / 注销。
  // 每拍调用一次（锁内算差异、锁外执行 schtasks）。见 scheduler.cpp 的说明。
  void sync_rtc_tasks(int64_t now);

  // 外部新建 / 恢复活动计划时，在提交计划的同一把锁内调用。
  void notify_new_schedule_locked(int64_t now);

  std::string listen_;
  std::string token_;
  int64_t start_epoch_ms_;
  std::mutex mutex_;
  std::condition_variable_any tick_cv_;
  std::vector<Schedule> schedules_;
  // 已布防的 RTC 定时器。不变式：与 status == Armed 的唤醒条目一一对应。
  // 它是句柄的唯一持有者，power::release_wake_timer 是唯一释放路径（且每条只释放一次）。
  std::vector<WakeTimer> wakes_;
  // 待办的「RTC 唤醒任务」注册 / 注销（受 mutex_ 保护，由 tick 排空执行）。
  // 为什么不直接在建计划时同步做：schtasks.exe 要几百毫秒，占住 UI 线程会明显卡顿；
  // 而调度线程每 500ms 一拍，排空它不占界面。休眠动作之前会先排空（见 tick）。
  std::vector<RtcRequest> rtc_ops_;
  // 已经登记在任务计划程序里的 RTC 唤醒任务：计划 id → 到期时刻。
  // 每拍按计划表对齐一次（而不是在每个改动点手动同步）：建计划 / 撤销 / 到点收链 /
  // 重复续排 / 启动恢复都会自动反映过去，漏一处就留下一个「到点把机器叫醒」的残留任务。
  std::map<std::string, int64_t> rtc_armed_;
  // RTC 唤醒任务的注册 / 注销入口（可替换；默认走 wake_rtc）。
  RtcHook rtc_hook_;
  // 上一次注册失败后的「不要重试到」时刻（epoch 毫秒）。schtasks 失败时别每 500ms
  // 重试一次（那是既费 CPU 又刷屏的错误），30 秒后再试。
  int64_t rtc_retry_not_before_ms_ = 0;
  // 启动后的第一次对齐会顺带清理任务计划程序里的残留任务（进程被强杀等留下的）。
  bool rtc_cleaned_ = false;
  // RTC 唤醒任务注册失败**是否已经通知过用户**（只提醒一次，否则每 30 秒的重试会刷屏）。
  bool rtc_arm_failure_notified_ = false;
  // 上一拍 tick 的时刻（epoch 毫秒，受 mutex_ 保护，空闲时为 0）。
  // 活动期间远大于拍间隔的空档说明进程被冻结过（机器睡着 / 休眠）。
  // 到期时刻是否落在空档里是判断当时机器是否在睡的依据（见 wake_outcome.h）。
  int64_t last_tick_ms_ = 0;
  // 「唤醒后保持清醒」窗口（受 mutex_ 保护：tick 写、UI 线程经 keep_awake_until_ms() 读）。
  wake_keepawake::Window keep_awake_;
  // 强制结束保持清醒的一次性请求。与 tick_cv_ 的等待判据共用 mutex_，避免丢唤醒。
  bool end_keep_awake_requested_ = false;
  // 投递给 UI 的事件队列（受 mutex_ 保护：tick 写、UI 线程 take_notices() 排空）。
  // 有上限：UI 线程若长时间没排空（极端情况），也只丢新事件，不让队列无限增长。
  std::vector<Notice> notices_;
  uint64_t seq_ = 1;
  // 计划集合修订号（受 mutex_ 保护）。只增不减，仅用于「变了没」的比较。
  uint64_t revision_ = 0;
};

}  // namespace scheduler
