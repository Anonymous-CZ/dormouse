// 性能监控的采样宿主（后台线程 + 加锁快照）。
//
// 为什么单开线程、而不是在主心跳里采：单拍要枚举全部进程（每个都要 OpenProcess +
// GetProcessTimes + GetProcessMemoryInfo），还要每 3 秒做一次 WMI 查询（200~800ms 量级）。
// 放在 UI 线程等于把 200ms 的逻辑心跳拖成不可控 —— 本项目已经为此吃过一次亏
// （见 docs/display-control-feasibility.md 的「优化记录 3.12.3」：抬主心跳导致 CPU 20%+）。
//
// 为什么**按需**起停而不是常驻：没人看这项数据时（性能页没打开、高温守卫没在保持清醒窗口内）
// 采样纯属白花 CPU。UI 线程每拍调一次 set_wanted()，状态变化才真正起停线程 ——
// 与「开启声音锁才开始采集」是同一条取舍。
#pragma once

#include <cstdint>
#include <vector>

#include "metrics.h"
#include "metrics_math.h"

namespace gui {
namespace metrics_host {

// 一拍的完整结果。所有字段都来自**同一次**采样，不会出现「CPU 是这一拍的、Top3 是上一拍的」。
struct Snapshot {
  // 榜单行。进程占用 + 「能不能结束」的判定结果 —— 判定在**采样线程**做：
  // 绘制帧里一次系统调用都不做（这是本项目对绘制路径的硬要求），
  // 而判定只涉及最多 9 个 PID，采样线程完全负担得起。
  struct Row {
    uint32_t pid = 0;
    std::string name;
    double cpu_pct = 0;  // 整机口径，0~100
    double mem_mb = 0;
    double gpu_pct = 0;
    bool kill_allowed = false;
    // 不允许结束的原因（空 = 允许）。界面直接显示它并置灰按钮，不自己拼文案。
    std::string kill_reason;
  };

  bool valid = false;  // 至少成功采到过一拍
  int64_t sampled_at_ms = 0;
  metrics_math::SensorSample system;
  // 全部进程的原始占用（**不含**「能不能结束」的判定）。
  // 给悬停任务栏提示按 PID 查单个应用用：提示要覆盖**任何**被悬停的程序，
  // 而榜单只有前几个。判定不做是因为每行要一次 query_process，只对榜单行值得做。
  std::vector<metrics_math::ProcessUsage> all_processes;

  // 贴底悬浮条展示的应用数。比页面上的前三多几个：悬浮条是竖向列表，一行放得下，
  // 而「占用最高的前 6 个」比前 3 个更接近用户想看的「谁在吃资源」。
  static constexpr size_t kOverlayRowCount = 6;
  // 悬浮条用的榜单（按 CPU 取前 kOverlayRowCount，含结束判定）。
  // **单独一份而不是复用 top_cpu**：页面与悬浮条是两个独立消费者，
  // 共用一份会让「页面想改成 Top5」直接改到悬浮条的布局与高度上。
  std::vector<Row> overlay_rows;

  // 三个榜单各取前三（GPU 榜在无后端时为空数组 —— 不是三个 0）。
  std::vector<Row> top_cpu;
  std::vector<Row> top_mem;
  std::vector<Row> top_gpu;
  // 因权限不足读不到占用的进程数（非提升运行时时被系统进程刷高）。
  // 界面据此如实说明「榜单可能漏掉高权限程序」，而不是显示 0 冒充「没占用」。
  int unreadable_processes = 0;
  unsigned logical_cores = 1;
};

// UI 线程每拍调用。wanted 由「（性能页可见 || 高温守卫正在保持清醒窗口内）
// 且「性能监控页」开关（config.toml metricsEnabled）开着」决定。
void set_wanted(bool wanted);
bool running();

// 云端上报这一路。与 set_wanted **独立**：网页端的历史曲线要求数据持续流，
// 若只有本地页面被看着才采样，用户平时不开本地页面时云端就一条数据都没有 ——
// 「网页端能看历史」这条需求直接落空。由 config.toml 的 metricsEnabled 决定 ——
// 同一个开关也是本地采集的总开关（见 window.cpp tick_metrics）。
void set_cloud_wanted(bool wanted);
bool cloud_wanted();

// 采样计数：每成功采到一拍自增。UI 侧拿它和上一帧的值比较，
// 相同就跳过重绘（与 kTimerMeter 的「内容没变不重绘」同一范式）。
uint64_t revision();

// 加锁拷贝当前快照。UI 线程调用，不要在工作线程调。
Snapshot snapshot();

// 按 PID 查该进程当前占用（悬停任务栏提示用；命中返回 true）。
// 走 all_processes 线性扫描（几百项，1 秒最多问几次，代价可忽略）——
// 刻意不为它建哈希表：采样每秒重建一次全表，维护索引的代价比扫一遍还高。
bool find_process(uint32_t pid, metrics_math::ProcessUsage& out);

// ── 结束进程（本机榜单行内「结束」，与云端 kill_process 共用一套判据）──
//
// 为什么必须有后台执行器：这条链路是「WM_CLOSE → 最多 3 秒宽限 → 终止进程树」，
// 在 UI 线程同步做等于把窗口冻住最多 3 秒 —— 软件控制页的「关闭软件」早就为此走过
// 后台线程（见 kMsgProgramResult 的注释），这里不能破例。
//
// 用法：UI 线程先调 kill_in_flight() 拦重入，再调 request_kill()；结果在每拍用
// take_kill_result() 取走并播报。
struct KillResult {
  bool ok = false;          // 进程最终确实结束了
  std::string name;         // 目标名（用于播报）
  std::string message;      // 结果文案（成功与失败都有话说，不允许静默）
};

// 是否有一次结束操作在途。在途时 request_kill 会直接返回 false（调用方提示「上一个还在进行」）。
bool kill_in_flight();
// 发起一次结束。返回 false 表示已有操作在途（未发起）。
// 调用方必须**已经**过 metrics_math::evaluate_kill 判定 —— 这里不再重复安全判据。
bool request_kill(uint32_t pid, const std::string& expected_name);
// 取走结果（取到返回 true，之后同一结果不会再返回第二次）。
bool take_kill_result(KillResult& out);

// 停止采样线程与结束进程工作线程，并等待它们退出（退出清理时调用，
// 必须早于 GDI+/COM 反初始化）。两条 worker 均使用 std::jthread：
// 采样先 request_stop 再唤醒并 join，结束进程 worker 也在此处兜底 join。
void stop();

// ── 云端上报（1 秒一拍 → 一分钟一条，批量取走）──

// 被丢掉的桶数量。只在队列溢出（> 5 分钟没发出去）时增长。
// 必须暴露出来：丢桶是**静默**的，不暴露的话「云端曲线缺了一段」永远查不出原因
//（是设备离线？还是客户端队列溢出？）。网页端可据此提示。
uint64_t cloud_dropped_count();

// 取走就绪的聚合样本（云端工作线程调用）。最多 max_count 条 ——
// 与服务端单次接受的上限（300 条 = 5 分钟）对齐，避免一次请求过大。
size_t take_cloud_samples(std::vector<metrics_math::CloudSampleFields>& out, size_t max_count);

// 当前瞬时值，供心跳快照的 metrics 字段使用。与历史样本分开：
// 心跳 20s 一拍只回答「现在是多少」，历史曲线靠 take_cloud_samples。
metrics_math::CloudSampleFields cloud_current_fields();

// **仅调试路径使用**：在当前线程同步采一拍并写入快照。
//
// 为什么需要它：--screenshot 离屏路径不创建窗口、不进消息循环，因此不会有采样线程 ——
// 截图上永远停在「正在采集第一拍…」，榜单行（结束按钮 + 不可结束的原因）这一整段
// 绘制路径根本没被走到，「截图看着没问题」就是假的。单拍耗时几十毫秒（WMI 那次到几百
// 毫秒），且只发生在调试截图路径上，可以接受。
// 只有在采样线程**未运行**时才可以调用（它会直接写快照，与采样线程并发就是数据竞争）。
void sample_once_for_debug();

}  // namespace metrics_host
}  // namespace gui
