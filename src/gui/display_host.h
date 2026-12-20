// 显示与音量页的后台执行器（唯一跨线程出入口）。
//
// 为什么必须有这一层：`display::get_brightness/set_brightness` 走 DDC/CI（dxva2），
// 单屏读或写都可能阻塞数百毫秒；`display::diagnose_power` 要 CreateProcess 起
// powercfg；`display::monitor_off/on` 是带 2s 超时的 HWND_BROADCAST。这些一旦放在
// 绘制帧里同步调用，整个窗口会卡住（甚至拖窗口都不跟手）。
//
// 线程模型（与 updater / cloud_link 同款）：
//   UI 线程：request_refresh() / request_apply() 入队（只碰锁保护的队列）
//   工作线程：串行执行系统调用 → 把结果写进结果槽 → PostMessage(kMsgDisplayResult)
//   UI 线程：收到消息后 take() 取走结果并落到 UiState，随后 invalidate()
// 工作线程绝不触碰 UiState / FrameContext / 任何 GDI+ 对象。
//
// 队列是「覆盖式」的：刷新与操作各占一个槽位，同一槽位的新请求直接顶掉旧的。
// 于是拖动滑块时每帧入队的操作会被合并成「松手前最后一次」，DDC 写入次数从
// 每移动一像素一次降到每次拖动一次 —— 显示器固件有速率限制，这点很关键。
#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include <windows.h>

#include "display.h"
#include "volume.h"
#include "wake_policy.h"

namespace gui {
namespace display_host {

// 请求种类。音量/亮度都是绝对值（UI 侧已算好），避免工作线程再算一遍导致两边不一致。
enum class ReqKind {
  Refresh,        // 读真值：主音量 + 静音 + 逐屏亮度
  SetVolume,      // arg = 0~100
  ToggleMute,     // 静音开关（新状态由 volume 层返回）
  SetMute,        // arg = 1 静音 / 0 取消静音
  SetBrightness,  // arg = 0~100，monitor_index = -1 表示全部屏
  MonitorOff,
  MonitorOn,
  Diagnose,       // powercfg /requests + 空闲时长
  // 唤醒页的「唤醒定时器电源策略」探测：powercfg /q … RTCWAKE + 当前供电方式。
  // 放在这个执行器里而不是新开一个线程/模块：它和 Diagnose 一样是「起 powercfg 抓 stdout」
  // 的一次性慢调用，共用「唯一跨线程出入口」最省事，也不会把 CreateProcess 放进绘制帧。
  WakePolicy,
  // ── 逐软件音量（WASAPI 音频会话）──
  // 三个都用 (pid, session_id) 定位目标，见 request_session_apply 的说明。
  SetSessionVolume,  // arg = 0~100
  SetSessionMute,    // arg = 1 静音 / 0 取消静音
  RefreshSessions,   // 只枚举会话列表（不读 DDC/WMI，展开音量列表时用）
  // 屏幕信息（3.18.0「屏幕信息」展开块）：只枚举显示器身份/EDID（设备名、型号、序列号、
  // 硬件 ID、视频接口、物理尺寸）。同样一次 DDC/WMI 读写都不做 —— 亮度字段复用页面已有的
  // MonitorBrightness，因此这里若再读一轮 DDC 只会让一次「展开」平白多阻塞数百毫秒。
  RefreshMonitors,
  // 闲置检测的活动探测（3.19.0）：一次做完三层，逐层短路。
  // 是否允许第 3 层（powercfg，需管理员权限）走 request_probe_activity(bool allow_powercfg)，
  // 由 ApplyRequest::allow_powercfg 承载；这个 arg 字段不参与探测，调用方不要依赖它。
  // 结果恒 ok=true —— 探不到第 3 层是**降级信息**而不是失败，报 false 会让 window.cpp
  // 往显示页写 error 并弹 Toast（那不是用户点出来的操作）。
  ProbeActivity,
  // 按 (index → 百分比) 批量写回亮度（3.19.0 的闲置恢复）。
  // 必须成批下发：apply 槽是覆盖式的，连发 N 次 SetBrightness 只会留下最后一次。
  RestoreBrightness,
  ApplyAutomation,
};

// 游戏联动的一次批量系统设置操作。所有字段在工作线程内按固定顺序执行，
// 避免覆盖式操作槽让「音量 → 亮度 → 静音」只剩最后一项。
struct AutomationApply {
  int volume = -1;  // -1 = 不修改
  bool set_muted = false;
  bool muted = false;
  int brightness = -1;  // >=0 = 把所有支持的屏设为该百分比
  std::vector<std::pair<int, int>> restore_brightness;  // index → 百分比
};

// 一次执行的结果（值语义）。
// 只有 Refresh / SetBrightness 会带 monitors；只有 Refresh / Diagnose 会带诊断字段。
// 因此用 has_monitors / has_diagnose 显式区分「本次没查」与「查了但为空」——
// 否则一次音量操作的结果会把页面上已有的亮度列表清空。
struct Snapshot {
  ReqKind kind = ReqKind::Refresh;
  // 产生本结果的「请求序号」（见 request_refresh / request_apply 的说明）。
  // 它是请求序号而非完成时刻：不要按 ReqKind 猜新鲜度，一律比 seq。
  uint64_t seq = 0;
  bool ok = false;          // 本次请求是否成功
  std::string error;        // 失败原因（成功为空）
  // 默认播放设备被换掉了（本结果由工作线程的空闲拍检测到，**不是**某次请求的回应）。
  // 此时结果里没有任何真值载荷：落地层要做的是「把属于上一台设备的旧真值全部作废并重读」，
  // 而不是拿它去覆盖页面。见 window.cpp 的 handle_display_result。
  bool device_changed = false;

  bool volume_ok = false;   // 音量真值是否可用（无音频端点时为 false）
  int volume = 0;           // 0~100
  bool muted = false;

  bool has_monitors = false;
  // true = monitors 只含「本次操作涉及的屏」（单屏亮度下发），落地时必须按 index 合并进
  // 既有全量列表，而不是整表替换；false = 一份完整的逐屏真值（刷新 / 全屏下发），照常覆盖。
  // 由产生数据的模块声明语义（见 do_set_brightness），避免落地层按 ReqKind 猜。
  bool monitors_partial = false;
  std::vector<display::MonitorBrightness> monitors;

  bool has_diagnose = false;
  bool diagnose_ok = false;
  std::string diagnose_requests;
  int idle_ms = 0;

  // 唤醒定时器电源策略结论（只有 WakePolicy 会带）。与 has_diagnose 同理：用显式标记区分
  // 「本次没查」与「查了但没读到」，否则一次音量操作的结果会把唤醒页已有的结论清成未知。
  bool has_wake_policy = false;
  wake_policy::Advice wake_advice;

  // 逐软件音量：本次结果是否带会话数据（同样区分「本次没查」与「查了但为空」）。
  bool has_sessions = false;
  // true = sessions 只含「被操作的那一条」（逐会话下发后回读），落地时必须按键合并进既有
  // 列表而不是整表替换；false = 一份完整的会话真值（枚举成功后的全量），照常覆盖。
  // 与 monitors_partial 同一范式，由产生数据的模块声明语义。
  bool sessions_partial = false;
  // 枚举本身是否成功。false = 无音频端点 / COM 不可用（此时 sessions 必然为空），
  // 界面据此在「展开按钮禁用」与「当前没有正在播放声音的程序」之间选文案。
  bool sessions_ok = false;
  std::vector<volume::SessionInfo> sessions;

  // 屏幕身份信息（只有 RefreshMonitors 会带）。同样用 has_xxx 区分「本次没查」与
  // 「查了但为空」：落地层若把它混进 has_monitors，一次屏幕信息采集就会把页面上的
  // 亮度列表清空（3.8.6 刚修过的那类缺陷）。恒为全量，不存在 partial 语义。
  bool has_monitor_info = false;
  std::vector<display::MonitorInfo> monitor_info;

  // 闲置检测的活动探测结论（只有 ProbeActivity 会带）。
  // 与 has_diagnose 同一范式：显式标记区分「本次没查」与「查了 = 无活动」，
  // 否则一次音量操作的结果会把结论清成「无活动」，下一次心跳就会误触发。
  bool has_idle_probe = false;
  bool idle_probe_active = false;  // true = 检测到活动，不算闲置
  std::string idle_probe_reason;   // 活动来源，供状态行显示
  // true = 会话已锁定 / 无交互桌面：既不是「有活动」也不该执行动作，调用方应跳过本次。
  bool idle_probe_skip = false;
  // 第 3 层（powercfg）是否**尚未证明**不可用。true = 本次没试或试成功了；
  // false = 真的起过 powercfg 并失败（需管理员权限）—— 界面必须如实显示
  // 「静音视频检测不可用」，不能当成「无活动」。被节流跳过的那一轮不算结论。
  bool idle_probe_powercfg_available = true;
};

// 启动工作线程。hwnd 用于结果回投（PostMessage），msg_result 通常传 kMsgDisplayResult。
// 幂等：重复调用只更新窗口句柄/消息号，不会起第二个线程。
void start(HWND hwnd, UINT msg_result);

// 停止并 join。必须在窗口销毁后的清理路径调用（与 updater::stop_worker 同处），
// 否则线程可能在进程退出阶段仍访问窗口句柄。
void stop();

// 工作线程是否已启动。离屏截图（--screenshot）等不建窗口的路径不会启动它，
// 调用方据此决定「要不要进入读取中状态」，免得页面永远停在「读取中…」。
bool running();

// 请求重读真值（进入页面 / 点「刷新」）。多次调用合并为一次。
//
// 返回值是本次请求的序号（同时在结果里以 Snapshot::seq 回投），0 = 请求未被接受
// （工作线程没起来，如 --screenshot 离屏渲染路径）。新鲜度判定只用它：
// 序号在入队时按顺序分配，工作线程串行执行且 apply 优先于 refresh，因此
// 「结果序号 < 某次下发序号」等价于「该结果产生于那次下发之前」——
// 这就是滑块不被过期真值拉回的判断依据（见 gui/display_intent.h）。
uint64_t request_refresh();

// 请求一次操作（音量 / 亮度 / 息屏 / 诊断）。同槽位覆盖式合并。
// 返回值语义同 request_refresh()。
uint64_t request_apply(ReqKind kind, int arg, int monitor_index = -1);

// 只枚举会话列表（音量 + 静音真值），不读 DDC/WMI。
// 与 request_refresh() 共用刷新槽（覆盖式合并），因此连续展开/收起只会做一次枚举。
// 展开软件音量列表时用它而不是 request_refresh()：后者会顺带做一轮 DDC/WMI 读取，
// 单屏可阻塞数百毫秒，而这次交互根本不需要亮度值。
uint64_t request_session_refresh();

// 只采集屏幕身份信息（设备名 / 型号 / 序列号 / 硬件 ID / 视频接口 / 物理尺寸），
// 不读 DDC/WMI 亮度、不枚举音频会话。展开「屏幕信息」块时用它，返回值语义同
// request_refresh()。
//
// 同样共用刷新槽（覆盖式合并），因此反复展开/收起只采集一次，且用户随后点「刷新」
// 亮度时以最后一次入队的种类为准。刷新槽后到的种类会顶掉先到的，所以这条请求不会
// 顺带把亮度假值一起读回来 —— 亮度的真值仍由 CMD_DISPLAY_REFRESH 那条路径负责。
uint64_t request_monitor_info_refresh();

// 逐会话下发（音量 arg = 0~100；静音 arg = 1/0）。
//
// 目标是 (pid, session_id) 而不是枚举下标：IAudioSessionEnumerator 的顺序跨次不稳定，
// 按下标下发会写到别的程序上（而这类错误在界面上表现为「调 A 软件把 B 软件调了」，
// 极难复现）。工作线程在执行时按键重新查找会话，因此枚举与执行之间即使列表变过，
// 也不会写错对象；找不到即回失败「该程序已停止播放声音」。
// pid == 0 表示系统声音会话。返回值语义同 request_refresh()。
uint64_t request_session_apply(ReqKind kind, int arg, uint32_t pid,
                               const std::string& session_id);

// 请求一次活动探测。allow_powercfg=false 时只做音频会话与系统忙两层。
uint64_t request_probe_activity(bool allow_powercfg);

// 请求按 (monitor index → 百分比) 批量写回亮度。空列表时返回 0（不入队）。
uint64_t request_restore_brightness(const std::vector<std::pair<int, int>>& levels);

// 请求一次游戏联动批处理。返回值语义同 request_apply()。
uint64_t request_automation_apply(const AutomationApply& request);

// UI 线程取走结果。无结果返回 false（不阻塞、不等待）。
bool take(Snapshot& out);

}  // namespace display_host
}  // namespace gui
