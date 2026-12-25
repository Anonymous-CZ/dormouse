#include "gui/metrics_host.h"

#include <windows.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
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

std::mutex g_mutex;                       // 保护 g_snapshot / g_revision / g_running
runtime_scheduler::Scheduler g_sampler;   // 采样任务由统一调度器的单 worker 承载，按需启停
bool g_running = false;
uint64_t g_revision = 0;
Snapshot g_snapshot;

// 无锁读的两个量：UI 线程每拍都要问一次，不值得为它加锁。
std::atomic<bool> g_wanted{false};
// 云端上报这一路（见 set_cloud_wanted 的注释：它是「性能页没打开时也要持续采样」的唯一理由）。
std::atomic<bool> g_cloud_wanted{false};
std::atomic<uint64_t> g_revision_atomic{0};

// 把榜单条目补上「能不能结束」的判定。判定需要进程的可执行全路径与真实进程名，
// 因此这里对最多 3 个 PID 各做一次 query_process（毫秒级以下，采样线程完全负担得起）。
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

// 采集一拍。函数体内**只碰局部与入参**，因此不需要持锁 —— 这是本模块能既不阻塞 UI
// 又不出数据竞争的关键：慢活在锁外做完，锁内只做一次结构体赋值。
Snapshot collect(metrics::Collector& collector) {
  Snapshot next;
  next.system = collector.sample();
  auto processes = collector.sample_processes(true);
  next.top_cpu = to_rows(metrics_math::top_n(processes, metrics_math::kTopCount, metrics_math::SortKey::Cpu));
  next.top_mem = to_rows(metrics_math::top_n(processes, metrics_math::kTopCount, metrics_math::SortKey::Memory));
  next.top_gpu = to_rows(metrics_math::top_n(processes, metrics_math::kTopCount, metrics_math::SortKey::Gpu));
  // 悬浮条：按 CPU 取前 6（行内要把 CPU 与内存一起看，因此内存榜不另外取一份）
  next.overlay_rows = to_rows(metrics_math::top_n(processes, Snapshot::kOverlayRowCount,
                                                  metrics_math::SortKey::Cpu));
  next.all_processes = processes;
  next.unreadable_processes = collector.last_unreadable_processes();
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
// 队列上限 = report_device_metrics 单次接受的上限（300 条 = 5 分钟）。
// 超出就丢最旧的：宁可历史曲线缺几分钟，也不让一次 HTTP 请求把 100MB 的采样发出去。
constexpr size_t kCloudQueueMax = 300;
// 被丢掉的桶计数。drop 是**静默**的，因此必须有地方能看见它 —— 否则「云端曲线缺了一段」
// 永远查不出原因（是设备离线？还是客户端队列溢出？）。
std::atomic<uint64_t> g_cloud_dropped{0};

metrics_math::SampleAggregate g_cloud_agg;
// 桶内的累计进程占用（每秒并入这一拍的前三，封桶时再 top_n 取整分钟的前三）。
// 不能直接记住某一拍的结果：进程随时在起停，整分钟里占用最高的那个很可能只出现在
// 其中几拍里。
std::vector<metrics_math::ProcessUsage> g_cloud_top;
int64_t g_cloud_bucket_start_ms = 0;
std::vector<metrics_math::CloudSampleFields> g_cloud_queue;

// 采样线程调用（持锁）。把这一拍累进当前桶，跨桶就封桶入队。
void cloud_accumulate_locked(const metrics_math::SensorSample& sample,
                             const std::vector<Snapshot::Row>& top_rows, int64_t now_ms) {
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
      const std::vector<metrics_math::ProcessUsage> best =
          metrics_math::top_n(g_cloud_top, metrics_math::kTopCount, metrics_math::SortKey::Cpu);
      metrics_math::append_top_rows(fields, best, metrics_math::kTopCount);
      if (g_cloud_queue.size() >= kCloudQueueMax) {
        g_cloud_queue.erase(g_cloud_queue.begin());
        g_cloud_dropped.fetch_add(1, std::memory_order_relaxed);
      }
      g_cloud_queue.push_back(fields);
    }
    g_cloud_agg = metrics_math::SampleAggregate{};
    g_cloud_top.clear();
    g_cloud_bucket_start_ms = bucket;
  }
  metrics_math::aggregate_add(g_cloud_agg, sample);
  // 并入这一拍的前三，并顺手收敛规模：整分钟最多 180 行（3 × 60 拍），
  // 每拍都 top_n 一次是 O(n log k)，可忽略。
  for (const auto& row : top_rows) {
    metrics_math::ProcessUsage usage;
    usage.pid = row.pid;
    usage.name = row.name;
    usage.cpu_pct = row.cpu_pct;
    usage.mem_mb = row.mem_mb;
    usage.gpu_pct = row.gpu_pct;
    g_cloud_top.push_back(usage);
  }
  g_cloud_top = metrics_math::top_n(g_cloud_top, metrics_math::kTopCount * 4,
                                    metrics_math::SortKey::Cpu);
}

void sampling_step(std::shared_ptr<metrics::Collector> collector) {
  Snapshot next = collect(*collector);
  bool reschedule = false;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_running) return;  // 采样期间被要求停止：丢掉这一拍，不再写状态
    g_snapshot = std::move(next);
    ++g_revision;
    g_revision_atomic.store(g_revision, std::memory_order_relaxed);
    // ⚠️ 必须读 g_snapshot，不能读 next：上面那行 std::move 已经把 next 的
    // vector 成员搬空（move 之后对象「有效但未指定」，vector 实际为空），
    // 读 next.top_cpu 会永远得到空榜单 —— 而采样数值照样正常入库，
    // 于是「曲线有数据、每条的 top 都是空数组」，非常难从界面上看出来。
    // 实测抓到过一次：云端 device_metric_samples.top 全为 []，top_len = 0。
    cloud_accumulate_locked(g_snapshot.system, g_snapshot.top_cpu, power::now_epoch_ms());
    reschedule = g_running;
  }
  if (reschedule) {
    // 这一拍完成后把下一拍作为延迟任务排回调度器；stop() 会清掉未开始的任务并 join。
    g_sampler.post_after(std::chrono::milliseconds(metrics_math::kDefaultPollMs),
                         [collector = std::move(collector)]() mutable {
                           sampling_step(std::move(collector));
                         });
  }
}

void start_sampling() {
  bool stop_scheduler = false;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_running) return;
    if (!g_sampler.start()) return;
    g_running = true;
    // Collector 在每次线程启动时**重新构造**：CPU 占用靠两拍增量算出来，
    // 沿用上一次运行留下的基线会让「停止采样 10 分钟后再打开页面」的第一拍算出一个
    // 跨了 10 分钟的假占用率。新实例的第一拍是「不可用」，界面显示 -- 才是诚实的。
    auto collector = std::make_shared<metrics::Collector>();
    const auto handle = g_sampler.submit([collector] { sampling_step(collector); });
    if (handle == 0) {
      g_running = false;
      stop_scheduler = true;
    }
  }
  // 不在 g_mutex 内调 scheduler.stop(): 它在等任务收尾时可能先要 g_mutex。
  if (stop_scheduler) g_sampler.stop();
}

}  // namespace

void sample_once_for_debug() {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (g_running) return;  // 采样线程在跑就什么都不做（并发写快照 = 数据竞争）
  metrics::Collector collector;  // 一次性实例：第一拍 CPU 占用会是「不可用」，这是诚实的
  Snapshot next = collect(collector);
  g_snapshot = std::move(next);
  ++g_revision;
  g_revision_atomic.store(g_revision, std::memory_order_relaxed);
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

// ── 云端上报（性能页没打开时也要持续采样的唯一理由）──
//
// 为什么需要单独一个 wanted：网页端的历史曲线要求数据持续流。
// 若只有「性能页可见 || 守卫在保持清醒窗口内」才采样，那么用户平时不开本地页面时
// 云端就一条数据都没有 —— 「网页端能看历史」这条需求直接落空。
// 因此「性能监控页」开关（config.toml 的 metricsEnabled）也决定云端这一路。

void set_cloud_wanted(bool wanted) {
  if (wanted == g_cloud_wanted.load(std::memory_order_relaxed)) return;
  g_cloud_wanted.store(wanted, std::memory_order_relaxed);
  if (wanted) {
    start_sampling();
    return;
  }
  // 云端这一路关掉时，只有本地也没人要看了才真正停线程。
  if (!g_wanted.load(std::memory_order_relaxed)) stop();
}

bool cloud_wanted() { return g_cloud_wanted.load(std::memory_order_relaxed); }

uint64_t cloud_dropped_count() {
  return g_cloud_dropped.load(std::memory_order_relaxed);
}

// 取走就绪的聚合样本（云端工作线程调用）。最多 max_count 条：
// 与服务端单次上限对齐，避免一次请求过大。
size_t take_cloud_samples(std::vector<metrics_math::CloudSampleFields>& out, size_t max_count) {
  std::lock_guard<std::mutex> lock(g_mutex);
  const size_t count = g_cloud_queue.size() < max_count ? g_cloud_queue.size() : max_count;
  out.assign(g_cloud_queue.begin(), g_cloud_queue.begin() + static_cast<std::ptrdiff_t>(count));
  g_cloud_queue.erase(g_cloud_queue.begin(),
                      g_cloud_queue.begin() + static_cast<std::ptrdiff_t>(count));
  return count;
}

// 当前瞬时值（心跳快照的 metrics 字段）。与历史样本分开：心跳 20s 一拍，
// 只负责「现在是多少」；历史曲线靠 report_device_metrics 的一分钟聚合。
metrics_math::CloudSampleFields cloud_current_fields() {
  const Snapshot snap = snapshot();
  metrics_math::CloudSampleFields fields;
  fields.ts_ms = power::now_epoch_ms();
  const metrics_math::SensorSample& s = snap.system;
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
  fields.unreadable_processes = snap.unreadable_processes;
  fields.top.reserve(snap.top_cpu.size());
  for (const auto& row : snap.top_cpu) {
    metrics_math::ProcessUsage usage;
    usage.pid = row.pid;
    usage.name = row.name;
    usage.cpu_pct = row.cpu_pct;
    usage.mem_mb = row.mem_mb;
    usage.gpu_pct = row.gpu_pct;
    fields.top.push_back(usage);
  }
  return fields;
}

void set_wanted(bool wanted) {
  if (wanted == g_wanted.load(std::memory_order_relaxed)) return;
  g_wanted.store(wanted, std::memory_order_relaxed);
  if (wanted) {
    start_sampling();
    return;
  }
  // 本地这一路关掉时，只有云端也没人要看了才真正停线程。
  if (!g_cloud_wanted.load(std::memory_order_relaxed)) stop();
}

bool running() {
  std::lock_guard<std::mutex> lock(g_mutex);
  return g_running;
}

uint64_t revision() { return g_revision_atomic.load(std::memory_order_relaxed); }

Snapshot snapshot() {
  std::lock_guard<std::mutex> lock(g_mutex);
  return g_snapshot;
}

bool find_process(uint32_t pid, metrics_math::ProcessUsage& out) {
  if (pid == 0) return false;
  std::lock_guard<std::mutex> lock(g_mutex);
  for (const auto& item : g_snapshot.all_processes) {
    if (item.pid == pid) {
      out = item;
      return true;
    }
  }
  return false;
}

void stop() {
  bool was_running = false;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    was_running = g_running;
    if (was_running) g_running = false;
  }
  // 请求调度器停止并 join 正在采样的一拍（会持有 Collector，含 GPU 后端的 LoadLibrary
  // 句柄），清掉未开始的延迟任务；绝不能让线程活过进程退出阶段触碰已销毁的驱动/COM。
  g_sampler.stop();
  if (was_running) {
    {
      std::lock_guard<std::mutex> lock(g_mutex);
      // 停线程即「采集已关」：把最后一拍清掉，否则页面 / 悬浮条会一直停在关掉前的旧读数上
      // （用户看到的现象就是「关了『采集系统性能数据』数据还在」）。
      g_snapshot = Snapshot{};
      ++g_revision;
      g_revision_atomic.store(g_revision, std::memory_order_relaxed);
      // 采样已停且云端也不再要求：把云端聚合的待发队列与当前桶一并归还，不让它们
      // 随着停止残留到下次开启（队列上限 300 条，每条还带 top 榜单）。
      std::vector<metrics_math::CloudSampleFields>().swap(g_cloud_queue);
      std::vector<metrics_math::ProcessUsage>().swap(g_cloud_top);
      g_cloud_agg = metrics_math::SampleAggregate{};
      g_cloud_bucket_start_ms = 0;
    }
    g_wanted.store(false, std::memory_order_relaxed);
  }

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
