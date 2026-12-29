#include "gui/metrics_host.h"

#include <windows.h>

#include <atomic>
#include <chrono>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <thread>

#include "power.h"
#include "program_control.h"
#include "runtime_scheduler.h"

namespace gui {
namespace metrics_host {

namespace {

// 「结束进程」的宽限期。比 software control 给用户自配程序的 30 秒短得多：
// 远程/行内强杀的目标是「正在吃满 CPU 的那个」，拖 30 秒等于没解决问题；
// 3 秒足够 GUI 程序处理 WM_CLOSE（弹「是否保存」的也得在这个窗口内自己弹出来）。
constexpr int kKillGraceSec = 3;

std::jthread g_kill_thread;
std::mutex g_kill_mutex;
std::atomic<bool> g_kill_in_flight{false};
std::mutex g_kill_result_mutex;
KillResult g_kill_result;
bool g_kill_result_ready = false;

std::mutex g_mutex;  // 保护采样需求、快照、调度句柄和云端队列
metrics_math::SamplingPlan g_plan;
bool g_stopping = false;
runtime_scheduler::TaskHandle g_pending = 0;
uint64_t g_session = 0;        // 拦住「关 → 开」期间上一轮仍在执行的采样
uint64_t g_cloud_session = 0;  // 云端单独撤销时，本地采样仍可继续
Snapshot g_snapshot;
std::atomic<uint64_t> g_revision{0};

// 只有调度器的唯一 worker 访问 g_worker_state，构造、采样和释放驱动都在同一线程。
struct Sampler {
  metrics::Collector collector;
  bool had_processes = false;
};
std::optional<Sampler> g_worker_state;

// 把榜单条目补上「能不能结束」的判定。判定需要进程的可执行全路径与真实进程名，
// 仅可交互的榜单需要 query_process，单次最多处理悬浮条的 6 行。
//
// 为什么不放到绘制帧里做：绘制路径禁止任何系统调用（见本模块与 page_metrics 的注释）。
std::vector<Snapshot::Row> to_rows(const std::vector<metrics_math::ProcessUsage>& usage) {
  std::vector<Snapshot::Row> rows;
  rows.reserve(usage.size());
  for (const auto& item : usage) {
    Snapshot::Row row;
    row.pid = item.pid;
    row.name = item.name;
    row.cpu_pct = item.cpu_pct;
    row.mem_mb = item.mem_mb;
    row.gpu_pct = item.gpu_pct;

    metrics_math::KillTarget target;
    target.pid = item.pid;
    std::string queried_name;
    const bool readable = metrics::query_process(item.pid, queried_name, target.path);
    target.openable_medium = readable;
    target.is_self = item.pid == GetCurrentProcessId();
    // 名字必须与采样时看到的一致：两者之间只隔了几毫秒，不一致就说明原进程已退出、
    // 这个 PID 被复用了 —— 此时按下去就会杀错人。
    // 读不到名字（readable=false）也判为不一致，绝不因为「查不到」而放行。
    target.name_matches = readable && metrics_math::ascii_equal_ci(queried_name, item.name);
    target.name = readable ? queried_name : item.name;

    const metrics_math::KillDecision decision = metrics_math::evaluate_kill(target);
    row.kill_allowed = decision.allowed;
    if (!decision.allowed) row.kill_reason = decision.reason;
    rows.push_back(std::move(row));
  }
  return rows;
}

// 锁外采集。进程采样暂停后，复用系统传感器的 ACPI 可信度记忆，丢弃跨暂停期的进程 CPU 差分。
Snapshot collect(Sampler& sampler, const metrics_math::SamplingPlan& plan,
                 std::vector<metrics_math::ProcessUsage>& cloud_top) {
  auto& collector = sampler.collector;
  Snapshot next;
  next.system = collector.sample();
  if (plan.processes()) {
    auto processes = collector.sample_processes(true);
    if (!sampler.had_processes) {
      for (auto& process : processes) process.cpu_pct = 0;
    }
    next.unreadable_processes = collector.last_unreadable_processes();
    auto cpu = metrics_math::top_n(processes, plan.cpu_count(), metrics_math::SortKey::Cpu);
    if (plan.overlay) next.overlay_rows = to_rows(cpu);
    if (cpu.size() > metrics_math::kTopCount) cpu.resize(metrics_math::kTopCount);
    if (plan.page) {
      if (plan.overlay) {
        next.top_cpu.assign(next.overlay_rows.begin(), next.overlay_rows.begin() + cpu.size());
      } else {
        next.top_cpu = to_rows(cpu);
      }
      next.top_mem = to_rows(metrics_math::top_n(processes, metrics_math::kTopCount, metrics_math::SortKey::Memory));
      next.top_gpu = to_rows(metrics_math::top_n(processes, metrics_math::kTopCount, metrics_math::SortKey::Gpu));
    }
    if (plan.cloud) cloud_top = std::move(cpu);
    if (plan.taskbar_tip) {
      next.all_processes = std::make_shared<const std::vector<metrics_math::ProcessUsage>>(std::move(processes));
    }
  }
  sampler.had_processes = plan.processes();
  next.logical_cores = collector.logical_cores();
  next.sampled_at_ms = power::now_epoch_ms();
  next.valid = true;
  return next;
}

// ── 云端上报用的聚合队列 ──
//
// 为什么聚合必须跑在**采样线程**：它每拍本来就要产出样本，顺手累加即可；
// 放到云端工作线程就得把每拍样本再拷一份过去，而两个线程都要抢同一把锁。
//
// 桶按**墙钟**切（对齐到整分），不按样本计数：采样间隔可调（500ms~5s），
// 数够 60 个样本在慢档位下会跨一个多小时，历史曲线的时间轴就歪了。
constexpr int64_t kCloudBucketMs = static_cast<int64_t>(metrics_math::kAggregateSpanSec) * 1000;
// 队列上限 = report_device_metrics 单次接受的上限（300 条）。
// 超出就丢最旧的：宁可历史曲线缺几分钟，也不让一次 HTTP 请求把 100MB 的采样发出去。
constexpr size_t kCloudQueueMax = 300;
// 被丢掉的桶计数。drop 是**静默**的，因此必须有地方能看见它 —— 否则「云端曲线缺了一段」
// 永远查不出原因（是设备离线？还是客户端队列溢出？）。
std::atomic<uint64_t> g_cloud_dropped{0};

metrics_math::SampleAggregate g_cloud_agg;
// 分钟峰值和当前一拍分开，避免瞬时值误用历史前三。
std::vector<metrics_math::ProcessUsage> g_cloud_top;
std::vector<metrics_math::ProcessUsage> g_cloud_current_top;
int64_t g_cloud_bucket_start_ms = 0;
std::vector<metrics_math::CloudSampleFields> g_cloud_queue;
runtime_scheduler::Scheduler g_sampler;

// 采样线程调用（持锁）。把这一拍累进当前桶，跨桶就封桶入队。
void cloud_accumulate_locked(const metrics_math::SensorSample& sample,
                             const std::vector<metrics_math::ProcessUsage>& top_rows, int64_t now_ms) {
  const int64_t bucket = now_ms - (now_ms % kCloudBucketMs);
  if (g_cloud_bucket_start_ms == 0) {
    g_cloud_bucket_start_ms = bucket;  // 第一次采样：从当前桶开始，不从进程启动算
  } else if (bucket >= g_cloud_bucket_start_ms + kCloudBucketMs) {
    // 封桶。就绪判定用「至少采到过半样本」而不是 60：采样线程是按需起停的，
    // 页面开关、守卫开关都会让它中途停下，硬要 60 条会导致大量空桶入队。
    if (g_cloud_agg.count >= metrics_math::kAggregateSpanSec / 2) {
      metrics_math::CloudSampleFields fields =
          metrics_math::aggregate_to_fields(g_cloud_agg, g_cloud_bucket_start_ms);
      fields.backend = metrics_math::backend_name(sample.backend);
      fields.acpi_trusted = sample.cpu_temp_trusted;
      // 榜单取 CPU 前三（三个榜里它最稳定；GPU 榜无后端时是空的，传了也是空数组）。
      fields.top = std::move(g_cloud_top);
      if (g_cloud_queue.size() >= kCloudQueueMax) {
        g_cloud_queue.erase(g_cloud_queue.begin());
        g_cloud_dropped.fetch_add(1, std::memory_order_relaxed);
      }
      g_cloud_queue.push_back(std::move(fields));
    }
    g_cloud_agg = metrics_math::SampleAggregate{};
    g_cloud_top.clear();
    g_cloud_bucket_start_ms = bucket;
  }
  metrics_math::aggregate_add(g_cloud_agg, sample);
  metrics_math::merge_cpu_peaks(g_cloud_top, top_rows);
}

void reset_cloud_locked() {
  ++g_cloud_session;
  std::vector<metrics_math::CloudSampleFields>().swap(g_cloud_queue);
  std::vector<metrics_math::ProcessUsage>().swap(g_cloud_top);
  std::vector<metrics_math::ProcessUsage>().swap(g_cloud_current_top);
  g_cloud_agg = {};
  g_cloud_bucket_start_ms = 0;
}

void pause_sampling_locked() {
  ++g_session;
  if (g_pending) g_sampler.cancel(g_pending);
  g_pending = 0;
  // 与采样共用同一 worker，旧采集器一定先于下一次启动释放。切页时不等 WMI 或结束进程。
  g_sampler.submit([] { g_worker_state.reset(); });
  g_snapshot = {};
  g_revision.fetch_add(1, std::memory_order_relaxed);
}

void sampling_step(uint64_t session) {
  metrics_math::SamplingPlan plan;
  uint64_t cloud_session;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (session != g_session) return;
    g_pending = 0;
    plan = g_plan;
    cloud_session = g_cloud_session;
  }

  if (!g_worker_state) g_worker_state.emplace();
  std::vector<metrics_math::ProcessUsage> cloud_top;
  Snapshot next = collect(*g_worker_state, plan, cloud_top);

  std::lock_guard<std::mutex> lock(g_mutex);
  if (session != g_session) return;  // 慢查询期间曾全关，旧结果不能发布或续排
  if (plan.cloud && cloud_session == g_cloud_session) {
    g_cloud_current_top = std::move(cloud_top);
    cloud_accumulate_locked(next.system, g_cloud_current_top, next.sampled_at_ms);
  }
  if (!g_plan.taskbar_tip) next.all_processes.reset();
  std::swap(g_snapshot, next);  // 旧进程表在锁外释放
  g_revision.fetch_add(1, std::memory_order_relaxed);
  g_pending = g_sampler.post_after(std::chrono::milliseconds(metrics_math::kDefaultPollMs),
                                   [session] { sampling_step(session); });
}

}  // namespace

void sample_once_for_debug() {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (g_plan.active()) return;
  Sampler sampler;
  std::vector<metrics_math::ProcessUsage> unused;
  g_snapshot = collect(sampler, {.page = true}, unused);
  g_revision.fetch_add(1, std::memory_order_relaxed);
}

bool kill_in_flight() { return g_kill_in_flight.load(std::memory_order_relaxed); }

bool request_kill(uint32_t pid, const std::string& expected_name) {
  if (g_kill_in_flight.exchange(true, std::memory_order_relaxed)) return false;

  // 上一个线程已结束（在途标志为真时根本不会走到这里），join 是瞬时的。
  // 持有 g_kill_mutex 到新 worker 落位，避免 stop() 在 join 与赋值之间漏掉它。
  std::lock_guard<std::mutex> lock(g_kill_mutex);
  if (g_kill_thread.joinable()) g_kill_thread.join();

  g_kill_thread = std::jthread([pid, expected_name](std::stop_token) {
    KillResult result;
    result.name = expected_name;

    // 先取子树再发 WM_CLOSE：进程一退出，父子关系就查不到了，
    // 那时剩下的子进程会变成孤儿并继续吃 CPU（浏览器 / Electron 类软件的常见形态）。
    program_control::WindowsProcessApi api;
    const std::vector<DWORD> tree = api.child_tree(pid);
    api.send_close_messages({pid});
    const auto outcome = api.wait_for_exit(tree, kKillGraceSec, nullptr);
    if (outcome == program_control::WaitOutcome::Exited) {
      result.ok = true;
      result.message = "已结束 " + expected_name;
    } else {
      // 宽限期到点仍未退出：按树逐个终止。子树里可能已经有退出的，跳过即可。
      int terminated = 0;
      for (DWORD target : tree) {
        if (api.is_alive(target) && api.terminate(target)) ++terminated;
      }
      const bool gone = !api.is_alive(pid);
      result.ok = gone;
      result.message = gone ? ("已强制结束 " + expected_name +
                               (terminated > 1 ? "（含子进程）" : std::string()))
                            : ("未能结束 " + expected_name + "（可能受保护或需要更高权限）");
    }

    {
      std::lock_guard<std::mutex> lock(g_kill_result_mutex);
      g_kill_result = std::move(result);
      g_kill_result_ready = true;
    }
    g_kill_in_flight.store(false, std::memory_order_relaxed);
  });
  return true;
}

bool take_kill_result(KillResult& out) {
  std::lock_guard<std::mutex> lock(g_kill_result_mutex);
  if (!g_kill_result_ready) return false;
  out = g_kill_result;
  g_kill_result_ready = false;
  return true;
}

bool cloud_wanted() {
  std::lock_guard<std::mutex> lock(g_mutex);
  return g_plan.cloud;
}

uint64_t cloud_dropped_count() {
  return g_cloud_dropped.load(std::memory_order_relaxed);
}

// 取走就绪的聚合样本（云端工作线程调用）。最多 max_count 条：
// 与服务端单次上限对齐，避免一次请求过大。
size_t take_cloud_samples(std::vector<metrics_math::CloudSampleFields>& out, size_t max_count) {
  std::lock_guard<std::mutex> lock(g_mutex);
  const size_t count = g_cloud_queue.size() < max_count ? g_cloud_queue.size() : max_count;
  const auto end = g_cloud_queue.begin() + static_cast<std::ptrdiff_t>(count);
  out.assign(std::make_move_iterator(g_cloud_queue.begin()), std::make_move_iterator(end));
  g_cloud_queue.erase(g_cloud_queue.begin(), end);
  return count;
}

// 当前瞬时值（心跳快照的 metrics 字段）。与历史样本分开：心跳 20s 一拍，
// 只负责「现在是多少」；历史曲线靠 report_device_metrics 的一分钟聚合。
metrics_math::CloudSampleFields cloud_current_fields() {
  metrics_math::CloudSampleFields fields;
  fields.ts_ms = power::now_epoch_ms();
  std::lock_guard<std::mutex> lock(g_mutex);
  if (!g_plan.cloud || g_cloud_bucket_start_ms == 0) return fields;
  const metrics_math::SensorSample& s = g_snapshot.system;
  fields.cpu_pct = s.cpu_pct;
  fields.cpu_pct_valid = s.cpu_pct_valid;
  fields.mem_pct = s.mem_pct;
  fields.mem_pct_valid = s.mem_pct_valid;
  fields.gpu_pct = s.gpu_pct;
  fields.gpu_pct_valid = s.gpu_pct_valid;
  fields.gpu_temp_c = s.gpu_temp_c;
  fields.gpu_temp_valid = s.gpu_temp_valid;
  fields.cpu_temp_c = s.cpu_temp_c;
  fields.cpu_temp_valid = s.cpu_temp_valid;
  fields.fan_rpm = s.fan_rpm;
  fields.fan_valid = s.fan_valid;
  fields.acpi_trusted = s.cpu_temp_trusted;
  fields.backend = metrics_math::backend_name(s.backend);
  fields.unreadable_processes = g_snapshot.unreadable_processes;
  fields.top = g_cloud_current_top;
  return fields;
}

void set_wanted(metrics_math::SamplingPlan wanted) {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (g_stopping || wanted == g_plan) return;
  if (!g_plan.active()) {
    // 仅成功启动后才记录需求，失败时下一拍仍可重试。
    if (!g_sampler.start()) return;
    g_pending = g_sampler.submit([session = g_session] { sampling_step(session); });
    if (!g_pending) return;
  } else if (!wanted.active()) {
    pause_sampling_locked();
  }
  if (g_plan.cloud && !wanted.cloud) reset_cloud_locked();
  if (!wanted.taskbar_tip) g_snapshot.all_processes.reset();
  g_plan = wanted;
}

bool running() {
  std::lock_guard<std::mutex> lock(g_mutex);
  return g_plan.active();
}

uint64_t revision() { return g_revision.load(std::memory_order_relaxed); }

Snapshot snapshot() {
  std::lock_guard<std::mutex> lock(g_mutex);
  return g_snapshot;
}

bool find_process(uint32_t pid, metrics_math::ProcessUsage& out) {
  if (pid == 0) return false;
  std::lock_guard<std::mutex> lock(g_mutex);
  if (!g_snapshot.all_processes) return false;
  for (const auto& item : *g_snapshot.all_processes) {
    if (item.pid == pid) {
      out = item;
      return true;
    }
  }
  return false;
}

void stop() {
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_stopping = true;
    if (g_plan.active()) pause_sampling_locked();
    if (g_plan.cloud) reset_cloud_locked();
    g_plan = {};
  }
  // stop 会丢弃待执行任务。退出时先等最后一次清理完成，避免 GPU 驱动在进程析构期才卸载。
  // 此时不再有延迟任务，也不持有 worker 收尾需要的 g_mutex。
  while (!g_sampler.wait_idle(std::chrono::seconds(30))) {}
  g_sampler.stop();

  // 结束进程的工作线程可能正卡在 3 秒宽限里：必须等它收尾。
  // 它只碰 program_control 的 Win32 调用，与 GDI+/COM 无关，但仍要在进程退出前 join ——
  // 否则线程可能在 CRT 退出阶段继续跑。
  {
    std::lock_guard<std::mutex> lock(g_kill_mutex);
    if (g_kill_thread.joinable()) g_kill_thread.join();
  }
}

}  // namespace metrics_host
}  // namespace gui
