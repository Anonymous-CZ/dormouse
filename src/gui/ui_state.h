// 主窗口 UI 状态的唯一归属。
// 原先散落在 window.cpp 里的 ~40 个 g_ 全局变量全部收敛到此，
// 各模块通过显式传入 UiState& 读写，依赖方向一目了然，
// 也便于后续新增页面/功能时在一处登记状态。
#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <utility>
#include <unordered_map>
#include <vector>

#include "bright_schedule_store.h"
#include "automation_pipeline_store.h"
#include "cloud_poll_config.h"
#include "display.h"
#include "gui/display_intent.h"
#include "gui/display_page_math.h"  // 逐屏亮度行 / 软件音量行的状态与布局
#include "gui/hotkey_math.h"// 全局热键绑定（纯逻辑，无windows 依赖）
#include "gui/shot_toolbar_config.h"  // 截图工具栏的可配置次序 / 显隐 / 快捷键（3.42.0）
#include "gui/thermal_guard_math.h"  // ThermalGuardUi 的状态机（纯逻辑，无 Win32 依赖）
#include "gui/idle_watch_math.h"  // IdleWatchState 的动作/时长/目标归一
#include "gui/input_lock_math.h"  // InputLockState 的时长默认值 / 反悔窗口 / 紧急组合文案
#include "gui/power_countdown.h"  // DialogState::grace_total_ms 的默认值取 kCountdownMs
#include "gui/theme.h"
#include "gui/ui_ids.h"
#include "gui/widgets.h"  // RectF（本帧滑块轨迹）
#include "keyboard_heat_math.h"  // KeyboardState 的布局档位（纯逻辑，无 windows 依赖）
#include "metrics_math.h"  // MetricsState 的阈值默认值与榜单排序键
#include "plan_center_math.h"  // PlanCenterState 的缓存行与行引用
#include "power_remind.h"
#include "program_control.h"
#include "program_store.h"
#include "sound_lock.h"
#include "stats_daily.h"  // KeyboardState 的图表区间（纯逻辑，无 windows 依赖）
#include "updater.h"
#include "wake_keepawake.h"
#include "wake_policy.h"
#include "wake_repeat.h"

namespace gui {

// 「计划中心」列表里一行指向的实体：点击行内「取消」时按 source 分派到各自的接口
// （电源 → scheduler::cancel_schedule，软件 → program_host::delete_program_schedule）。
// 两边的 id 空间互不相干，只记 id 不记来源必然删错对象。
struct PlanRowRef {
  plan_center::Source source = plan_center::Source::Power;
  std::string id;
};

// 「计划中心」页状态（3.14.0 取代原「计划页 + 软件页关闭规则」两处入口）。
//
// 表单的字段随「计划类型」切换，因此把两套输入都留在这里（而不是 union）：
//   · 电源类（kind 0/1/2）：只需要 trigger / time / countdown；
//   · 软件类（kind 3/4）：还要 program_id（目标软件）。
// 两者的重复规则（repeat / weekdays / repeat_count）共用同一组字段 —— 两类计划在
// 语义上走的是同一份 wake_repeat::Spec，UI 不该各写一套。
struct PlanCenterState {
  bool open = false;  // 新建表单是否展开
  // 0=休眠 1=睡眠 2=唤醒 3=启动软件 4=停止软件（顺序与 ui_ids.h 的 kPlanKindCount 一致）
  int kind = 0;
  int trigger = 0;  // 0=倒计时（分钟） 1=定点时刻
  // 0=一次性 1=每天 2=工作日 3=每周指定星期（索引与 wake_repeat::Repeat 完全一致）
  int repeat = 0;
  // 每周指定星期：bit0 = 周日 … bit6 = 周六。默认周一~周五（与「工作日」同一起点，
  // 用户切到「每周」时多数想微调而不是从零开始勾）。
  uint8_t weekdays = static_cast<uint8_t>(wake_repeat::kWeekdaysMask);
  std::string countdown = "45";  // 倒计时用：分钟数（原生 EDIT）
  // 定点时刻用："HH:MM"，镜像自原生时间选择器（DTP）。与 countdown 分开是刻意的：
  // 一个框的语义随触发方式变，共用一份镜像会在来回切换时把另一种语义的值覆盖掉。
  std::string time = "08:00";
  // 重复次数：留空 / 0 = 不限。存原文而不是 int，才能区分「没填」与「填了 0」。
  std::string repeat_count;
  std::string label;
  std::string program_id;  // 软件类的目标（profile id）
  std::string error;

  // 本帧渲染出来的行（行号 → 来源 + id）。命中矩形与本表同为上一帧产物，
  // 点击时按下标取回即可定位到具体计划（与显示页回写滑块轨迹同一约定）。
  std::vector<PlanRowRef> visible_rows;

  // 「目标软件」弹层的候选项：打开弹层那一刻**拍下来的快照**（id + 名称）。
  // 刻意不每帧重读托管配置：行号 ↔ 软件 id 的映射必须与绘制时逐行一致，而配置随时可能被
  // 远程指令改动（弹层开着的时候新增一个软件，行号就整体错位，点第二行选中第三个软件）。
  std::vector<std::pair<std::string, std::string>> picker_items;

  // 聚合缓存：两个修订号 + 当前筛选都没变时，连字符串都不重拼，只按缓存的行走一遍绘制。
  // （列表最多几十行，但每帧重拼标题/到期串会让「页面静止时也不停分配」，
  // 与 3.12.3 那轮省电优化同一个取向。）
  // 注意：**倒计时不在缓存里** —— 它每帧都在变，由页面用 Row::due_at_ms 现算。
  uint64_t cached_power_revision = ~0ULL;
  uint64_t cached_program_revision = ~0ULL;
  int cached_filter = -1;
  std::vector<plan_center::Row> cached_rows;
};

// 内容区滚动（目前仅设置页内容会超出可视区）
struct ScrollState {
  float offset = 0.0f;      // 当前滚动偏移（像素）
  float max_offset = 0.0f;  // 本帧内容超出量（on_paint 每帧刷新）
  Page last_page = Page::Home;  // 换页时用于重置 offset
};

// 模态对话框种类。
// 刻意没有「Confirm」这一档：休眠 / 睡眠的二次确认弹窗已删除 —— 点击（本机或远程）即进入
// Grace 倒计时（10 秒，可取消），倒计时本身就是确认与反悔窗口。判定逻辑见
// gui/power_countdown.h（纯函数 + 单测）。
// PickProgram：计划中心「目标软件」选择弹层。它是**选择器**而非确认框（点一行即选中并关闭），
// 因此复用同一套模态遮罩与命令通道，但按钮语义不同。
// ResetToday：数据页「重置今日」确认框（3.43.0）。清掉今天的按键与鼠标统计是不可撤销的
// （历史每日数据不受影响），因此必须有一次明确确认 —— 参考 Tools3000 KeyStatsPage 的
// ConfirmModal 流程。
enum class DlgKind {
  None,
  Grace,
  Disarm,
  DisarmHibernate,
  Update,
  PickProgram,
  PickTime,
  ResetToday
};

struct DialogState {
  DlgKind kind = DlgKind::None;
  std::string action;              // "hibernate" | "sleep"（仅 Grace 倒计时用）
  int64_t grace_deadline_ms = 0;   // Grace 到期时刻
  // 本次倒计时的总时长（进度条按「剩余/总量」收缩）。默认就是标准的 10 秒；只有调试干跑
  // （--debug-no-suspend=N）会传别的值 —— 不记住它，进度条会按 10 秒算，干跑 40 秒时一直满格。
  int64_t grace_total_ms = power_countdown::kCountdownMs;
  // 本次倒计时是否来自远程指令。原先只用它拼一次 Toast 文案，3.9.2 起置顶浮层也要据此画
  // 「来自远程指令」徽章，所以必须落进状态（凭空补不出来），close() 一并清掉。
  bool from_remote = false;

  bool is_open() const { return kind != DlgKind::None; }
  void close() {
    kind = DlgKind::None;
    action.clear();
    grace_deadline_ms = 0;
    grace_total_ms = power_countdown::kCountdownMs;
    from_remote = false;
  }
};

// 「选择时刻」弹层（3.15.0，取代原生的 DTP 时间选择器）里的取值。
// 与 DialogState 分开是刻意的：DialogState 描述的是「哪一种弹层 + 它的通用字段」，
// 而这里是**某一个弹层独有的载荷**（跟 PlanCenterState::picker_items 同款处理）——
// 混进 DialogState 会让 close() 的清理逻辑越来越长，且与倒计时那些字段毫无关系。
struct TimePickerState {
  // 目标字段：0 = 计划中心表单的 plan_time，1 = 唤醒页的 wake_at。
  // 弹层只认这个编号，不认「哪个页面」—— 因此同一份面板能被两处复用。
  int target = 0;
  int hour = 8;    // 当前选中的小时（0..23）
  int minute = 0;  // 当前选中的分钟（0..59）
};

// 「计划即将自动执行」的在途提醒（由调度器的 Notice 驱动）。
// 刻意放 UiState 而不是 power_alert 模块内：它是 UI 会话状态（浮层窗口随时可能被销毁重建），
// 且「知道了」必须能把它按下去，不让下一拍又把它拉起来。
struct RemindAlertState {
  bool active = false;      // 有在途提醒（置顶浮层据此展示）
  bool dismissed = false;   // 用户已点「知道了」：本次提醒不再拉起浮层（计划照常执行）
  std::string schedule_id;  // 「取消计划」用
  std::string action;       // "hibernate" | "sleep"
  std::string label;        // 计划名（可空）
  int64_t due_at_ms = 0;    // 计划到期时刻（浮层据此显示剩余秒数）
};

// 升级推送状态。updater 工作线程只投递消息，所有字段都在 UI 线程改写。
struct UpdateState {
  // 云端最新发布信息（无论是否比当前版本新，供「已是最新」提示展示版本号）。
  updater::ReleaseInfo release;
  // release 严格新于当前版本（决定是否弹对话框 / 托盘气泡）。
  bool available = false;
  // 「立即升级」已发出，下载/校验/自替换进行中（按钮禁用 + 进度条 + 禁 Esc）。
  bool installing = false;
  // 本次检查由设置页手动触发：无论有无新版本都要给一次 Toast 反馈。
  bool manual = false;
  // 检查或安装的失败原因（对话框 / Toast 内展示）。
  std::string error;

  bool has_update() const { return available && !release.version.empty(); }
};

// 主页「确认认领」的检查态。只在 UI 线程读写：
// 点击时置 checking，收到 kMsgClaimChecked（或超时兜底）后清除。
// 云端线程不碰这里，结果一律经消息 + cloud_link 的结果槽移交。
struct ClaimCheckState {
  bool checking = false;      // 检查进行中：按钮显示「确认中…」并临时禁用（防重入）
  int64_t deadline_ms = 0;    // 超时兜底时刻：WM_TIMER 到点强制解除禁用，避免网络挂起卡死按钮
};

// 闲置检测（3.19.0）的**全部**状态。只有 UI 线程读写：调度线程 / 音频线程都不读它，
// 因此**不需要** power_remind 那种进程级原子量 —— 这里的字段就是唯一生效值，
// 别再照抄「再加一份原子量镜像」（存第二份就一定会漂）。
struct IdleWatchState {
  // ── 配置（生效值 + 输入框原文）──
  idle_watch_math::Action action = idle_watch_math::kDefaultAction;
  int minutes = idle_watch_math::kDefaultMinutes;  // 0 = 关闭（手改配置的显式关闭值）
  int dim_percent = idle_watch_math::kDefaultDimPercent;
  std::string minutes_text = std::to_string(idle_watch_math::kDefaultMinutes);
  std::string dim_percent_text = std::to_string(idle_watch_math::kDefaultDimPercent);
  // --debug-idle=N 的**内存覆盖**（0 = 无覆盖）——刻意与 minutes 分开：minutes 是 persist()
  // 序列化的配置值（settings_host::persist 写 s["idleMinutes"]），调试值写进去会被下一次
  // schedule_persist 落盘成用户的配置、并存活到下次正常启动（只影响本进程、不落盘的承诺就没了）。
  int debug_idle_minutes = 0;

  // ── 每拍取到的键鼠空闲时长（状态行显示用）──
  int64_t idle_ms = 0;

  // ── 探测记账 ──
  bool probing = false;                // 探测在途
  int64_t probing_since_ms = 0;        // 本次入队时刻（超时判据见 kProbeTimeoutMs）
  int64_t last_probe_ms = 0;           // 上次入队时刻
  int64_t last_powercfg_ms = 0;        // 上次做第 3 层的时刻
  bool powercfg_available = true;      // 第 3 层可用性（首次失败后置 false，不再重试）
  bool have_verdict = false;           // 是否已有结论
  bool verdict_active = false;         // 结论：有活动
  int64_t verdict_at_ms = 0;           // 结论时刻
  std::string probe_reason;            // 活动来源文案

  // ── 已执行的「调低亮度」──
  bool dimmed = false;
  // 调低前逐屏基线（index → 百分比），恢复时按容差比对后写回。
  std::vector<std::pair<int, int>> pre_dim;
  // 「需要先读一次显示真值再调低」：从没进过显示页时 dp.monitors 为空，
  // 没有基线就调低等于放弃恢复，因此先预热真值（与 3.17.0 热键预热同一套路）。
  bool pending_dim = false;
  // 「调低」的写入结果是否已落地：dimmed 是乐观置位（DDC/WMI 写入要数百毫秒），
  // 写入还没落地时 dp.monitors 仍是**调低前**的真值，此时恢复会被判成「用户自己改过」
  // 而一块屏都不写回 —— 屏幕留在暗处、应用却以为没调低过，也永不再试。
  bool dim_landed = false;
  // 发起「调低」的时刻。落地标记是正路；写入被后续操作顶掉 / 设备无响应时靠这个
  // 时间戳兜底放行恢复（上限见 idle_watch_math::kDimSettleMs）。
  int64_t dim_requested_at_ms = 0;

  // ── 「息屏」的闩锁 ──
  // 息屏一旦执行过就置位：反悔窗口状态（DisplayPageState::monitor_off_pending）在 Fire
  // 的那一拍就被清掉，表达不了「已经息过一次」，没有这个闩锁就会每 ~30 秒重播一次
  // MonitorOff + 一条 Toast + 一条托盘气泡（人不在的一夜能攒近两千条通知）。
  bool monitor_off_done = false;
  // 「这一轮闲置已经提示过动作无法执行」的闩锁。与 monitor_off_done 同一个缺陷类的补丁：
  // 调低亮度时若本机**没有支持亮度调节的显示器**（老外接屏读不通 DDC/CI、WMI 也没有），
  // 或锁屏被系统拒绝，start_action 只播报一次就返回，既不留痕也不清探测记账 ——
  // 于是每 ~30 秒的下一轮探测又会走到同一个播报（人不在的一夜同样能攒近两千条通知）。
  // 用户回来后由 !idle / 关闭 / 远程分支清掉，换档时也清。
  bool action_unavailable_logged = false;

  // ── 锁屏倒计时（息屏复用 DisplayPageState 的 monitor_off_*）──
  bool lock_pending = false;
  int64_t lock_deadline_ms = 0;
  bool lock_have_baseline = false;
  unsigned lock_input_tick = 0;
  int64_t lock_cancelled_at_ms = 0;  // 「已取消锁屏」提示窗口
};

// 临时禁用鼠标 / 键盘（3.21.0）的全部**界面**状态。只有 UI 线程读写。
//
// 生效值（钩子线程真正读的那一份掩码 + 截止时刻）在 gui/input_lock 的进程级原子量上，
// 这里的 mouse / keyboard / until_ms 只是镜像 —— 与 hotkey / sound_lock 同一约定：
// 本工程不给生效值保存第二份副本，存了第二份就一定会漂，而漂了的表现是
// 「设置页显示已禁用、实际没挂上钩子」（现场动一下鼠标就露馅）。
// 因此每次 apply / release 之后都要从 input_lock::state() 回读一次。
struct InputLockState {
  // ── 配置（落盘）：禁用时长（分钟）的**生效值**与输入框原文 ──
  int minutes = input_lock_math::kDefaultMinutes;
  std::string minutes_text = std::to_string(input_lock_math::kDefaultMinutes);

  // ── 界面镜像（回读自 input_lock::state()）──
  bool mouse = false;
  bool keyboard = false;
  int64_t until_ms = 0;  // 解除时刻（epoch 毫秒，0 = 未禁用；云端回显也读它）

  // ── 3 秒反悔窗口（只给本机点击路径用；远程指令立即生效）──
  // pending_* 是「到点后要落成的目标」，不是「当前生效值」：锁定中再加禁一个设备时，
  // 目标是「已锁的 + 新加的」，因此不能只记被点的那一个。
  bool pending = false;
  int64_t pending_deadline_ms = 0;
  bool pending_mouse = false;
  bool pending_keyboard = false;

  // 「已取消禁用」提示的展示窗口（0 = 无，>0 = 该时刻起 kCancelledHintMs 内显示）
  int64_t cancelled_at_ms = 0;

  // 最近一次装钩失败的原因（空 = 正常）。由 kMsgInputLockStatus 落地。
  // 状态行据此把「开关开着但钩子没挂上」如实画出来，而不是谎称已禁用。
  std::string error;
};

// 性能监控页（3.20.0）状态。
//
// 刻意**不在这里存采样值**：CPU/GPU/温度那些数由 metrics_host 的采样线程产出、经加锁快照
// 读取。这里再存一份必然漂 —— 快照会被采样线程整体替换，UI 侧再拷一份就慢一拍，
// 而进程榜的「行下标 → PID」一旦与绘制时不同源，点「结束」就会杀错进程。
struct MetricsState {
  // ── 界面：榜单选择（0 = CPU / 1 = 内存 / 2 = 显卡，与 metrics_math::SortKey 同序）──
  int list_key = 0;

  // ── 阈值输入框原文。与下面的生效值分开：用户改了还没点「应用」时不该落盘 ──
  std::string cpu_max_text = std::to_string(metrics_math::kDefaultCpuMaxC);
  std::string gpu_max_text = std::to_string(metrics_math::kDefaultGpuMaxC);
  std::string fan_max_text = std::to_string(metrics_math::kDefaultFanMaxRpm);
  std::string notify_sec_text = std::to_string(metrics_math::kDefaultNotifySec);

  // ── 生效值（落 config.toml，thermal_guard 读它）──
  // 性能监控页开关（config.toml 的 metricsEnabled）。默认**关**：关着时侧栏不显示「性能
  // 监控」页，也不采样（本地页面与网页端历史曲线都没数据）。与 guard_enabled 刻意分开：
  // 守卫会动电源，采样只是读个数。
  bool metrics_enabled = false;
  bool guard_enabled = false;   // 「监控可手动关闭」
  bool trust_acpi_cpu = false;  // 信任 ACPI 热区温度作判据（默认关，见可行性文档 §2）
  int cpu_max_c = metrics_math::kDefaultCpuMaxC;      // <= 0 = 该项关闭
  int gpu_max_c = metrics_math::kDefaultGpuMaxC;      // <= 0 = 该项关闭
  int fan_max_rpm = metrics_math::kDefaultFanMaxRpm;  // <= 0 = 该项关闭
  int notify_sec = metrics_math::kDefaultNotifySec;
  metrics_math::GuardAction guard_action = metrics_math::GuardAction::Hibernate;

  // 贴底悬浮条（todo 第 8 条）开关。3.20.2 起**默认关**：它是常驻的贴底顶层窗口，
  // 属于「只有明确想要的人才需要」的形态 —— 默认开等于每个用户一装就多一个窗口，
  // 而想用的人在性能监控页同一张卡片上打开即可。
  // （3.20.0 曾按「默认关用户根本不知道它存在」反转为默认开，现按实际反馈调回；
  //  配置文件里已写过键的用户按自己存的值走，只有缺键与恢复默认才落到这里。）
  bool overlay_enabled = false;
  // 悬停任务栏按钮时的自绘占用提示（todo 第 8 条原话那个手势）。3.20.2 起同样默认关：
  // 它常驻一个检测线程（每拍做一次 UI Automation 命中任务栏按钮，一次几十毫秒）。
  bool taskbar_tip_enabled = false;
  // 通知区**第三方托盘图标**也弹占用（3.20.6）。默认关，且与上面那个主开关独立：
  // 托盘图标常驻、本来就有系统自己的 tooltip，要不要多这一层由用户自己决定；
  // 系统图标（显示隐藏的图标 / 开始 / 网络 / 音量 / 时钟…）不受这个开关影响，永远不弹。
  // 只在主开关打开时有意义（主开关关着 = 整条检测链路都不存在）。
  bool tray_tip_enabled = false;

  // ── 本帧「占用前三」榜单的行模型 ──
  // 命中矩形是**上一帧产物**，点击时按下标取回 PID。PID 会被系统复用，因此连名字一起记，
  // 执行前二次校验（与云端 kill_process 的 expected_name 是同一份判据）。
  struct Row {
    uint32_t pid = 0;
    std::string name;
  };
  std::vector<Row> rows;

  // ── 高温守卫的运行时态（3.20.0）──
  // 全部只有 UI 线程读写（判定与执行都在 UI 心跳里），因此不需要任何原子量/锁 ——
  // 这也正是 `wake_keepawake` 那条「生效值只存进程级原子量」规则**不适用于这里**的原因：
  // 那里的读者是调度线程，这里的读者就是写者自己。
  struct ThermalGuardUi {
    thermal_guard_math::State state;
    // 已决定执行电源动作，正在等「保持清醒请求确实被撤下」。
    // 见 gui/thermal_guard.cpp 的执行闸门：抢在调度线程撤下请求之前休眠，
    // 系统会被自己那条 ES_SYSTEM_REQUIRED 顶着不睡。
    bool action_pending = false;
    int64_t action_decided_ms = 0;
    // 最近一拍的判定输入镜像：页面只负责画，不能自己去问调度器「窗口还活着吗」
    //（那要在绘制帧里抢调度器的锁，而绘制路径的规矩是不做任何查询/系统调用）。
    // 由 tick() 每拍刷新，页面读它拼状态文案。
    bool window_active = false;
    int exceeded_mask = 0;
  };
  ThermalGuardUi guard;
};

// 设置页状态（config_store 读入后在此缓存）
struct SettingsState {
  bool autostart = false;
  bool minimize_to_tray = true;
  // 「执行前提醒」开关。生效值落在 power_remind::enabled_value（调度线程读它），
  // 本字段只反映 UI 上的开关状态，翻转时必须同步原子量（见 commands.cpp 的 CMD_SET_REMIND）。
  bool remind = true;
  ThemeMode theme = ThemeMode::System;

  // 拉取间隔有两份表示：输入框原文（UI 用）+ 生效整数值（云端线程原子读取）。
  // 两者只在「应用」成功时同步，修改时注意保持一致。
  std::string cloud_poll_interval_text = std::to_string(cloud_poll_config::kDefaultIntervalSec);
  std::atomic<int> cloud_poll_interval_sec{cloud_poll_config::kDefaultIntervalSec};

  // 上报间隔（向云端同步能力状态）：同样两份表示，语义与拉取间隔一致。
  // 云端线程按 min(拉取, 上报) 走一轮，任一到期即轮（见 cloud_poll_config::next_cycle_sec）。
  std::string cloud_push_interval_text =
      std::to_string(cloud_poll_config::kDefaultPushIntervalSec);
  std::atomic<int> cloud_push_interval_sec{cloud_poll_config::kDefaultPushIntervalSec};

  // 「唤醒后保持清醒」时长（分钟，0 = 关闭）的输入框原文。
  // 刻意**不**在此再存一份生效值：真值是 wake_keepawake.h 里的进程级原子量（调度线程无锁读，
  // 见 wake_keepawake::default_minutes），存第三份副本只会引入漂移。
  std::string wake_keep_min_text = std::to_string(wake_keepawake::kDefaultMinutes);

  // 「执行前提醒」提前量的输入框原文。生效值同理落在 power_remind.h 的原子量上
  // （调度线程要读，不能只存在 GUI 状态里）。
  std::string remind_lead_text = std::to_string(power_remind::kDefaultLeadSec);

  // 已提示过升级的版本号（config.toml 的 lastNotifiedUpdate）。同一个版本只主动
  // 提示一次，避免每次启动都弹窗；用户仍可在设置页手动检查。
  std::string last_notified_update;

  // 配置写入防抖：合并短时间内的多次改动，避免每次拨动开关都写一次磁盘
  bool persist_dirty = false;
  int64_t persist_deadline_ms = 0;

  // 设置页「关于」块里的版本历史是否展开（3.14.2）。刻意**不落盘**：默认每次启动都收起
  // （只显示最新一条改动），展开是「当下想看看」的一次性动作，没有持久化价值。
  bool history_expanded = false;

  // ── 全局热键（3.16.0）──
  //
  // 这里**只有界面镜像**。生效值（钩子线程真正读的那一份）在 hotkey_host 的进程级原子量上
  // —— 与 sound_lock / wake_keepawake 同一约定，本工程不给「生效值」保存第三份副本：
  // 存了第二份就一定会漂，而漂了的表现是「设置页显示已绑定、按下去没反应」。
  //
  // 载入时从 hotkey_host 回读（settings_host::load），每次修改后立刻 apply_config 回写，
  // 于是「显示的」与「生效的」永远是同一个。
  hotkey_math::Binding hotkey_bindings[hotkey_math::kActionCount];
  bool hotkey_enabled = false;
  int hotkey_step_percent = hotkey_math::kDefaultStepPercent;

  // 正在录制的动作下标（-1 = 不在录制）。只有 UI 线程读写。
  //
  // 录制态的判定**只认这一个字段**：窗口过程里的 WM_KEYDOWN / WM_SYSKEYUP 都先看它。
  // 它同时驱动三件事：① 主窗口吞掉这些按键（否则 Ctrl+3 之类会同时切页）；
  // ② hotkey_host::set_capture_active(true) 让全局键盘钩子透传（否则钩子先把按键吃了，
  // 录制永远录不到第一下）；③ 界面上那一行高亮 + 显示「按下组合键…」。
  int hotkey_recording = -1;
  // 本次录制要绑定的触发方式（滚轮上 / 滚轮下 / 键盘）。刻意**独立于 bindings[row]**：
  // 进入录制时不能先改 bindings[row].trigger —— 用户点「录制」又按 Esc 取消是常事，
  // 顺手把旧绑定的触发方式改了就成了「我明明点了取消，怎么变了」。
  hotkey_math::Trigger hotkey_recording_trigger = hotkey_math::Trigger::None;
  // 录制捕获时的修饰键快照。录制**滚轮**类绑定时按下修饰键只更新它、不提交，
  // 提交时机是「最后一个按下的修饰键被抬起」—— 直接在按下时提交无法区分「还要再加一个
  // Shift」和「就按这些」，而按下即提交会让「Ctrl+K」根本录不出来（按 Ctrl 就结束了）。
  uint8_t hotkey_recording_mods = 0;
  // 录制超时兜底（5 秒）。走 kTimerUI 的既有心跳检查，不新开定时器 —— 没有它，
  // 用户点完「录制」又去干别的，这个状态会一直挂着并吞掉所有按键。
  int64_t hotkey_recording_deadline_ms = 0;
};

// 「截图」页状态（3.23.0）。
//
// 这份结构是**界面镜像**，真值在 config.toml（热键另在 hotkey_host 的原子量上）。
// 发起截图时由 screenshot_host 拍一份快照交给覆盖层 —— 覆盖层运行期间不再回读界面，
// 因此「用户正在截图时页面上改了配置」不会让这次截图的行为中途变形。
//
// 所有字段命名与 config.toml 的键一一对应（去掉 screenshot 前缀），
// 这样「配置文件里看到 screenshotBackend」与「这里是 backend」一眼能对上。
struct ScreenshotPageState {
  std::string backend = "dxgi";  // dxgi（极速）| gdi（省内存）| auto（先试极速再回退）
  // 3.35.6：默认档从「控件」提到「元素(UIA)」。控件档走 Win32 子窗口链，对
  // VSCode / Chrome 这类 Electron/Chromium（单 HWND）应用等于整窗 —— 用户反馈
  // 「只能选整个 VSCode」的根因之一。UIA 档已改为向下递归找最深元素（snap.cpp）。
  int detect_level = 2;          // 0 整窗 / 1 控件 / 2 UIA
  int theme = 0;                 // 0 跟随系统 / 1 亮 / 2 暗
  bool exit_ask = true;
  bool long_on_scroll = false;   // 框选后在选区内滚动滚轮拼接成长图（3.31.0 起）
  // 长截图拼接策略（3.34.0）：
  //   stitch_sticky_top —— 顶部固定区检测（默认开）：sticky 表头不重复拼进画布，
  //     也不会在丢帧后被当成正文把视口拉回顶部。
  //   stitch_side_fixed —— 左右侧栏继承（默认关）：每行的边距列统一成画布首行。
  bool stitch_sticky_top = true;
  bool stitch_side_fixed = false;
  int format = 0;                // 0 PNG / 1 JPG / 2 BMP
  int jpeg_quality = 90;
  bool also_save = false;
  int name_template = 0;         // 0..6（见 gui/screenshot_naming.h）
  // 「文件名模板」下拉是否展开。纯 UI 瞬态，不落盘 —— 关掉程序再开不应该还挂着个下拉。
  bool template_dropdown_open = false;
  std::string save_dir;          // 输入框原文（UTF-8；空 = 系统「图片」目录）
  bool block_fullscreen = false; // 全屏程序前台时让出热键
  std::string block_apps;        // 输入框原文：`|` 分隔的程序名
  bool pin_top = true;           // 贴图恒置顶
  bool pin_border = true;        // 贴图悬停时画高亮边框（关掉后贴图完全干净）

  // 工具栏可配置项（3.42.0）：普通截图 / 长截图 / 贴图编辑共用同一份配置。
  shot_toolbar_config::Config toolbar = shot_toolbar_config::defaults();
  // 以下为「工具栏设置」分组的纯 UI 瞬态，不落盘：
  //   toolbar_record_index —— 正在录制快捷键的项下标（-1 = 未录）
  //   toolbar_record_mods  —— 录制时按住的修饰键快照（实时提示用）
  //   toolbar_rows         —— 本帧各行矩形（逻辑坐标），拖拽重排据此判落点
  //   toolbar_drag_index   —— 正在拖拽的源行下标（-1 = 未拖）
  //   toolbar_drag_target  —— 拖拽落点插入槽位（0..n）
  int toolbar_record_index = -1;
  uint8_t toolbar_record_mods = 0;
  int64_t toolbar_record_deadline_ms = 0;
  std::vector<RectF> toolbar_rows;
  int toolbar_drag_index = -1;
  int toolbar_drag_target = -1;  // 拖拽落点插入槽位（0..n；与源行同值表示不移动）

  // 抓屏诊断（最近一次截图的结果；由 screenshot_host 回填，截图页原样展示）。
  // 刻意**不在绘制帧里做探测** —— dxgi_available() 要建 D3D11 设备（几十毫秒），
  // 与显示页「慢调用全在后台线程」同一条规矩。
  std::string diag_backend;   // "gdi" | "dxgi"（空 = 还没截过）
  std::string diag_note;      // 回退真因（空 = 正常）
  int64_t diag_ms = 0;
  int diag_monitors = 0;
  std::string dxgi_reason;    // DXGI 不可用的真因（空 = 可用）
  bool dxgi_checked = false;
  std::string last_error;     // 上一次发起失败的文案（页面用 danger 色显示）
};

// 计划持久化（plans.json）的落盘节奏。由 gui/plan_host 维护，其他模块只读。
// 判脏用「调度器修订号」而不是每个命令点手工标脏：tick 造成的「已执行」与重复续排
// 同样要落盘，漏标一次就会在下次启动时把已经执行过的计划恢复回来。
struct PlanPersistState {
  uint64_t seen_revision = 0;  // 已知的调度器修订号（变化即需落盘）
  int64_t deadline_ms = 0;     // 防抖到期时刻（合并短时间内的连点）
  bool dirty = false;          // 有未写入的变更（写失败时保持为 true，下一拍重试）
};

// 已授权软件托管。store 与 process_api 由 UI 线程与云端线程共享，
// 所有读写一律经 program_host 收口，不要在别处直接碰。
struct ProgramHostState {
  program_store::Store store;
  program_control::WindowsProcessApi process_api;
  // mutable：FrameContext 的只读快照访问器（const UiState&）要在这里加锁后拷贝纯数据。
  // 逻辑 const 不变式由锁本身保证 —— 拷贝完立刻放锁，屏上不会出现半个状态。
  mutable std::recursive_mutex mutex;

  // 软件配置数，供设置页无锁展示（profiles 只在启动时读入，运行期不变）。
  // 原先设置页每帧无锁读 store.profiles.size()，与云端线程持锁遍历同一容器构成竞争。
  std::atomic<int> profile_count{0};

  // 软件计划集合的修订号（3.14.0）：计划中心每帧要聚合两类计划，靠它 O(1) 判断
  // 「要不要重建缓存行」，不做每帧字符串拼接。只增不减，仅用于比较。
  std::atomic<uint64_t> schedule_revision{0};

  // 启用中的软件计划条数（侧栏「计划中心」角标）。由 program_host::mark_schedules_changed
  // 在锁内重算后无锁读取 —— 不在这里放「每帧加锁遍历」的写法：那会把 UI 帧与云端线程
  // 抢同一把 recursive_mutex，且纯属白做。
  std::atomic<int> active_schedule_count{0};
};

// 软件联动流水线的界面状态（运行状态只在 UI 线程读写）。
// store 是唯一配置副本，pipeline_host 的 worker 只拿到触发时的值快照。
struct PipelineRunSummary {
  uint64_t run_id = 0;
  std::string status = "idle";   // idle / running / succeeded / failed / cancelled
  std::string node_id;
  std::string message;
};

struct PipelineUiState {
  automation_pipeline::Store store;
  // 每条流水线各自的上一拍进程采样（进程启动/退出边沿判定）。
  std::unordered_map<std::string, automation_pipeline::ProcessSampleState> process_samples;
  std::unordered_map<std::string, PipelineRunSummary> runs;
};

// 软件控制页的一次在途启停请求（异步执行期间按钮显示「启动中 / 关闭中」并禁用）。
// 只在 UI 线程读写；工作线程不碰这里，结果经 kMsgProgramResult 回投后由
// program_host::apply_runner_result 负责清理。
struct ProgramPendingOp {
  std::string program_id;
  bool is_start = false;
  // 兜底期限（now_ms 基准）。0 = 不设期限（提权启动要等用户点 UAC，没有合理上限）；
  // 其余情况下正常一定由结果消息解除，这里只防「结果永远不回」把按钮永久禁用。
  int64_t deadline_ms = 0;
};

struct ProgramsPageState {
  bool pipelines_workspace = false;
  bool form_open = false;
  bool editing = false;
  std::string selected_id;
  std::string name;
  std::string executable_path;
  std::string arguments;
  std::string working_directory;
  std::string process_name;
  std::string window_title;
  std::string graceful_timeout = "30";
  bool elevate = false;
  bool force_terminate = false;
  bool close_before_hibernate = false;
  bool close_before_sleep = false;
  // 流水线及节点分别使用草稿，取消编辑不会改动已保存的配置。
  bool pipeline_form_open = false;
  automation_pipeline::Pipeline pipeline_draft;
  bool node_form_open = false;
  automation_pipeline::Node node_draft;
  std::string node_value;
  std::string pipeline_error;
  // 本帧可见行到稳定 ID 的映射，滚动时也不会耗尽动态命令号段。
  std::vector<std::string> visible_program_ids;
  std::vector<std::string> visible_pipeline_ids;
  std::vector<std::string> visible_node_ids;
  // 3.14.0：原先这里还有一组 rule_*（「关闭规则」区块的表单状态）。该区块整体并入
  // 计划中心后一并删除 —— 留着字段就等于留着「状态在、界面没了」的半截功能。
  std::string error;
  // 在途启停请求（见 ProgramPendingOp）。行内「启动 / 关闭」按钮据它切换文案并禁用。
  std::vector<ProgramPendingOp> pending_ops;
};

// 显示与音量页状态。
//
// 分工：真值（音量/静音/逐屏亮度/诊断）由 display_host 工作线程读写，
// 结果经 kMsgDisplayResult 回投后由 display_page_apply 落到这里；本结构只保存
// 「最近一次结果」与本地交互值。拖动滑块期间只改这里的本地值（不碰设备），
// 松手才入队一次 Apply —— DDC 写入有速率限制，绝不允许每帧下发。
struct DisplayPageState {
  bool refreshing = false;    // 真值读取在途：刷新按钮禁用并显示「读取中…」
  int volume = 50;            // 本地主音量 0~100
  bool muted = false;
  bool volume_ok = true;      // false = 无可用音频端点（音量卡整体降级）
  std::vector<display::MonitorBrightness> monitors;
  bool bright_ok = false;     // 至少有块屏支持亮度调节（否则整卡降级并给出原因）

  // ── 逐软件音量（音量卡片展开后的列表）──
  // 展开状态只在本次运行期记忆（不落配置）：它是「这次想不想看混音台」的临时意图，
  // 不是需要跨启动保持的偏好。
  bool volume_expanded = false;
  bool sessions_ok = false;      // 会话枚举是否可用（false = 无音频端点 / COM 不可用）
  // 是否已经拿到过一次完整的会话列表。与 sessions_ok 分开：刚展开、结果还没回来时两者
  // 都是 false（且列表为空），界面据此显示「正在读取…」而不是「读取失败」——
  // 后者会闪一下再变成空态文案，看起来像坏了一下。
  bool sessions_loaded = false;
  std::vector<display_page_math::SessionRow> sessions;
  std::vector<RectF> session_tracks;  // 本帧绘制产物：逐行滑块轨迹（拖拽换算用）

  // ── 逐屏亮度（每块屏一行滑块）──
  // 真值仍然是 monitors（唯一真源：快捷面板、merge_monitor_brightness、远程指令都读它），
  // bright_rows 只放「每行自己的」在途意图与拖动值，与 monitors **同序**（下标即行号），
  // 由 display_page_math::align_brightness_rows 在每次 monitors 变化后对齐。
  std::vector<display_page_math::BrightnessRow> bright_rows;
  std::vector<RectF> bright_tracks;  // 本帧绘制产物：逐屏滑块轨迹（拖拽换算用）

  // ── 屏幕信息（亮度卡片展开块，3.18.0）──
  // 与 volume_expanded 同一约定：展开状态只在本次运行期记忆，不落配置。
  bool monitor_info_expanded = false;
  // 采集在途。与 volume_expanded/sessions_loaded 的动机一致：刚展开、数据还没回来时，
  // 界面要显示「正在读取屏幕信息…」而不是空列表。
  bool monitor_info_loading = false;
  // 与 monitors 同一 index 空间（见 display::MonitorInfo::index），按 index 配对使用。
  // 这里**不含任何亮度字段** —— 通道 / 档位 / 归一化百分比一律取 monitors 那一份，
  // 避免同一次交互里出现两个亮度来源。
  std::vector<display::MonitorInfo> monitor_info;

  bool diagnose_ok = false;
  std::string diagnose_requests;
  int idle_ms = 0;
  bool diagnose_pending = false;  // 已发起诊断、结果还没回来（页面显示「请勿操作」提示）
  std::string error;  // 最近一次失败原因（页面顶部展示；新一次操作开始时清空）

  // 本帧绘制产物：主音量滑块轨迹矩形（拖拽换算用）。与 plans_visible_ids 同一约定 ——
  // 命中矩形与本字段同为上一帧产物，鼠标事件在两帧之间使用。
  RectF volume_track;
  bool volume_dragging = false;

  // 在途下发意图（乐观值）：用户刚拖到的值 + 本次下发的请求序号。结果回来之前显示以它
  // 为准，别让「产生于拖动之前」的真值把滑块拉回去 —— 面板每次弹出都会先发一轮刷新，
  // 其中逐屏亮度走 DDC/WMI 要数百毫秒，那正是「松手后先跳回旧值再跳新值」的来源。
  // 解锁在 window.cpp 的 handle_display_result（按 Snapshot::seq），规则见
  // gui/display_intent.h。逐屏亮度与逐软件音量的意图各有一份，分别在 bright_rows 与
  // sessions 的每一行里（一条滑块一个目标，共用一份会互相顶掉）。
  display_intent::Pending volume_set;

  // ── 声音锁（分频段实时检测 + 宽带压制，见 src/sound_lock.h）──
  //
  // 分工与其它真值一致：**生效值**在 sound_lock 的进程级原子量上（音频线程读它），
  // 这里只放「界面要画的东西」。两者只在开关/门限变更时同步一次，不要在别处各写一份。
  bool sound_lock_on = false;             // 开关状态（镜像自原子量）
  int sound_lock_limit = 80;              // 门限百分比（镜像自原子量）
  bool sound_lock_available = true;       // 采集是否可用（false 时给降级文案）
  std::string sound_lock_reason;          // 不可用原因（界面直接展示）
  sound_lock::Levels sound_lock_levels;   // 本帧电平快照（window.cpp 每拍取一次）
  bool sound_lock_levels_seen = false;    // 是否拿到过电平（区分「还没读到」与「读到零」）
  bool sound_lock_dragging = false;       // 门限红线正在拖动
  // ── 响应速度（3.15.2）：档位 + 两个自定义毫秒值 ──
  // 与上面同一分工：**生效值**在 sound_lock 的原子量上（音频线程每拍读它换算包络），
  // 这里只是镜像 + 拖动中的本地值。界面改档位/拖滑块时同时写原子量（实时生效）
  // 与这里（立刻重画），松手才防抖落盘。
  sound_lock_math::ResponsePreset sound_lock_preset = sound_lock_math::kDefaultResponsePreset;
  int sound_lock_attack_ms = sound_lock_math::kDefaultAttackMs;
  int sound_lock_recovery_ms = sound_lock_math::kDefaultRecoveryMs;
  bool sound_lock_attack_dragging = false;    // 「压低响应」滑块正在拖动
  bool sound_lock_recovery_dragging = false;  // 「恢复速度」滑块正在拖动
  // ── 峰值灵敏度（3.15.3）：时域真峰值参与判定的程度 ──
  // 同一分工：**生效值**在 sound_lock 的 g_peak_sense 原子量上（音频线程每拍读它），
  // 这里只是界面镜像。默认值与 sound_lock_math 同源（**关闭**），不要在这里另写一个字面量。
  sound_lock_math::PeakSense sound_lock_peak_sense = sound_lock_math::kDefaultPeakSense;
  // 本帧绘制产物：门限红线的拖动轨迹（与 volume_track 同一约定 —— 命中矩形与本字段同为
  // 上一帧产物，鼠标事件在两帧之间使用）。三条频段行的条 x/w **完全相同**，因此这里一份就够：
  // 拖任意一行都按同一把尺换算，三条红线也天然对齐成一列。
  RectF sound_lock_bar;
  // 两条自定义滑块的轨迹（同样是上一帧产物，供拖拽换算）。
  RectF sound_lock_attack_track;
  RectF sound_lock_recovery_track;
  // 上一帧**真正画出去**的表头内容（3.12.3 的省电判据）：表头定时器每拍比对一次，
  // 一模一样就一个像素都不重画 —— 开着锁但没放声音时（表最常待的状态）重绘降到 0。
  sound_lock_math::MeterPixels sound_lock_drawn;

  // ── 息屏按钮的 3 秒恢复窗口（云端 monitor_off 仍立即执行）──
  //
  // 第一次点击立即息屏，3 秒内再次点击同一按钮才点亮。鼠标移动和键盘输入不取消窗口。
  // 只有 UI 线程读写：起点由命令处理写，推进由主窗口 200ms 心跳（WM_TIMER）写，
  // 显示页与快捷面板只读。判定逻辑在 gui/monitor_off_countdown.h（纯函数，带单测）。
  bool monitor_off_pending = false;
  int64_t monitor_off_deadline_ms = 0;
  // 最近一次点亮或主动取消的反馈时刻（0 = 无），用于短暂显示结果。
  int64_t monitor_off_feedback_at_ms = 0;
};

// 定时亮度（3.22.0）的全部界面状态。只有 UI 线程读写（没有第二个读者，因此不需要锁）。
//
// 与「真值只有一份」的关系：entries 里的 percent / monitor_index 是**计划的目标值**，
// 不是当前亮度真值 —— 当前亮度永远读 st.display.monitors。计划条目不复制真值，
// 否则「执行失败后列表显示 30%」会让用户以为已经生效。
struct BrightScheduleUi {
  // 计划集合。顺序即列表顺序（新建的追加在末尾；早创建的排在前面，便于按时间扫读）。
  std::vector<bright_schedule::Entry> entries;
  // 修订号：任何增删改（含 tick 造成的「已执行 / 续排」）都自增。
  // 列表缓存与落盘判脏都只认它 —— 比在每个命令点手工标脏更不容易漏。
  uint64_t revision = 0;

  // ── 新建表单（展开后才有意义）──
  bool form_open = false;
  // 时刻 / 亮度 / 重复次数的输入框原文。与生效值分开是刻意的：用户改了还没点「保存」
  // 时不该影响任何东西，而三个控件都是原生 EDIT（失焦才写回绑定）。
  std::string time = "08:00";
  std::string percent = "50";
  std::string repeat_count;  // 留空 / 0 = 不限
  // 重复方式分段索引（与 wake_repeat::Repeat 取值同序：0 一次性 / 1 每天 / 2 工作日 / 3 每周）。
  int repeat = 0;
  // 每周模式勾选的周几（bit0 = 周日 … bit6 = 周六）。默认周一~周五：切到「每周」时
  // 多数人想微调而不是从零开始勾（与计划中心同一取向）。
  uint8_t weekdays = static_cast<uint8_t>(wake_repeat::kWeekdaysMask);
  // 目标屏下标（-1 = 全部屏）。由卡片上的循环按钮在「全部屏 + 各可用屏」间轮转。
  int target_monitor = -1;
  // 保存失败的原因（空 = 无错误）。页面在表单下方一行展示。
  std::string error;

  // ── 列表行缓存（本帧绘制产物）──
  // 只在修订号变化时重建：每帧重拼字符串会让页面静止时也不停分配（与计划中心的
  // cached_rows 同一取向）。id 是取消按钮的唯一定位手段，必须与绘制同源。
  struct Row {
    std::string id;
    std::string time_text;   // "08:00"
    std::string detail;      // 重复描述 + 亮度 + 目标屏
    std::string next_text;   // 下次执行（本地 "MM-DD HH:MM"；已停用为空）
    bool active = false;
  };
  std::vector<Row> rows;
  uint64_t cached_revision = ~0ULL;

  // ── 落盘节奏（与 plan_host 同款：2s 防抖 + 失败 5s 重试）──
  uint64_t persist_seen_revision = 0;
  int64_t persist_deadline_ms = 0;
  bool persist_dirty = false;
};

// ── 显示取值：拖动值（调用方处）> 在途意图 > 设备真值 ──
//
// 显示页与快捷面板共用这三个薄封装：两处各写一份「什么时候显示本地值」的判断迟早会
// 漂移（历史上的抽搐正是「面板拖动期间有保护、松手后没有」）。拖动中的值仍由调用方
// 自己优先返回（它只存在于拖拽态里），这里只负责「松手之后、结果回来之前」这一段。
inline int display_volume_shown(const DisplayPageState& dp) {
  return display_intent::shown_value(dp.volume_set, dp.volume);
}

// 第 row 行（与 dp.monitors 同序）当前应显示的亮度**百分比**；-1 = 读不到 / 不支持。
// 三级优先：拖动中的本地值 → 在途下发目标值 → 设备真值（见 display_intent.h）。
// 行状态与 monitors 失配时（理论上不该发生）退化成设备真值，绝不读别的屏的行状态
// —— 那会把「A 屏的在途值」显示到 B 屏上。
inline int display_brightness_shown_at(const DisplayPageState& dp, int row) {
  if (row < 0 || row >= static_cast<int>(dp.monitors.size())) return -1;
  const display::MonitorBrightness& monitor = dp.monitors[static_cast<size_t>(row)];
  if (row < static_cast<int>(dp.bright_rows.size())) {
    const display_page_math::BrightnessRow& state = dp.bright_rows[static_cast<size_t>(row)];
    if (state.monitor_index == monitor.index) {
      if (state.drag_active) return state.drag_value;
      if (display_intent::masks(state.set, monitor.index)) return state.set.value;
    }
  }
  return display::brightness_percent(monitor);
}

// 某块屏当前应显示的亮度百分比（-1 = 读不到 / 不支持）。
// 供只有 monitor 快照、没有行号的调用方使用（快捷面板的逐屏行）；返回 -1 时由调用方
// 决定怎么呈现：面板显示 0% + 禁用态，显示页写「不支持」。
// 不支持亮度调节的屏不参与覆盖：写进去也不会生效，掩掉反而把「不支持」显示成数字。
inline int display_brightness_row_shown(const DisplayPageState& dp,
                                        const display::MonitorBrightness& monitor) {
  const int row = display_page_math::brightness_row_of(dp.bright_rows, monitor.index);
  if (row >= 0) return display_brightness_shown_at(dp, row);
  return display::brightness_percent(monitor);
}

// 「数据」页（3.43.0）状态。
//
// 只存**用户的展示意图**（页面开关 + 键盘布局档位 + 图表区间），不存任何统计数字 ——
// 计数在 keyboard_count / mouse_count 的钩子线程，历史在 gui/stats_host，页面每帧取快照，
// 这里再存一份必然与它们不同步。
//   · enabled：config.toml 的 keyboardEnabled，默认**开**（新页面首装即可见）。关掉时既隐藏
//     侧栏入口、又同时卸载键盘与鼠标两个钩子（不再统计），重新打开后同一天的已计数据继续累加。
//   · layout：config.toml 的 keyboardLayout（"104" / "87" / "68" / "60"，旧值 "65" 也认），默认 104 全键盘。
//     持久化是需求要求（重启保留用户选的档位）。
//   · range：图表区间（今日 / 近 7 天 / 本月 / 本年），**不落盘**：属于一次会话的浏览状态，
//     每次打开都从近 7 天看起（与 Tools3000 的默认一致）。
struct KeyboardState {
  bool enabled = true;
  keyboard_heat::Layout layout = keyboard_heat::Layout::Full104;
  stats_daily::Range range = stats_daily::Range::Week;
};

struct UiState {
  Page page = Page::Home;

  // 当前鼠标悬停的命令 ID。跨帧保留（不是每帧数据），故放在 UiState 而非 FrameContext；
  // 模态对话框打开时由 window.cpp 屏蔽为 CMD_NONE。
  Cmd hover_id = CMD_NONE;

  // 光标在客户区里的逻辑坐标（-1 = 未知 / 鼠标已离开窗口）。只在 window.cpp 的
  // WM_MOUSEMOVE 里写，绘制帧只读。
  // 为什么 hover_id 不够：命中表只回答「光标在哪个目标上」，不回答「在这个目标里的哪个
  // 位置」。数据页折线图要按光标横向位置选最近的数据点（stats_daily::nearest_point_index），
  // 而绘制帧不做系统调用（拿不到 GetCursorPos），只能由消息处理顺手记下来。
  float hover_x = -1.0f;
  float hover_y = -1.0f;

  // ── 悬浮功能提示（tooltip）──
  // 全部由 window.cpp 在鼠标事件 / WM_TIMER 里维护，绘制层（overlays::draw_tooltip）只读。
  // 拆成四个字段而不是「一个字符串 + 一个 bool」的原因：
  //   - anchor 必须跟 tooltip 同生共死（命中表每帧重建，矩形来自命中目标，与绘制同源）；
  //   - since 决定「停住多久才弹」，避免横扫一排按钮时闪出一串气泡。
  std::string hover_tooltip;              // 当前悬停目标的提示文案（空 = 无提示）
  RectF hover_tooltip_anchor;             // 被指控件矩形（命中表里那一份）
  int64_t hover_since_ms = 0;             // 本次悬停起点（now_ms）
  bool hover_tooltip_shown = false;       // 延时已过、可以绘制

  ScrollState scroll;
  DialogState dialog;
  TimePickerState time_picker;
  RemindAlertState remind_alert;
  UpdateState update;
  ClaimCheckState claim;
  // 计划中心（3.14.0）：表单 + 聚合缓存 + 本帧行引用。原「计划页」的 plans_form /
  // plans_filter / plans_visible_ids 三者合并进这一个结构。
  PlanCenterState plan_center;
  int plans_filter = 0;  // 0=全部 1=待执行 2=已结束（列表筛选，两类来源共用）

  // 主页 InfoBar 的会话内关闭状态（不持久化）
  bool dismiss_hibernate_warn = false;
  bool dismiss_unclaimed = false;

  std::string wake_hours = "6";
  std::string wake_at = "07:30";

  // 定点唤醒的重复方式（分段选择器索引，取值与 wake_repeat::Repeat 对齐：
  // 0 = 一次性 / 1 = 每天 / 2 = 工作日 / 3 = 每周指定星期）。
  // 这里只是「用户当前的选择意图」（点分段按钮即改）。**不要**把它当成任何真值：
  // 3.10.0 起重复日程记在每条计划上，本字段只决定「下次布防用哪种」以及重启后的回填。
  int wake_repeat_sel = wake_repeat::index_of(wake_repeat::Repeat::Once);
  // 唤醒页「每周」勾选的周几（bit0 = 周日 … bit6 = 周六）。默认周一~周五。
  uint8_t wake_repeat_weekdays = static_cast<uint8_t>(wake_repeat::kWeekdaysMask);
  // 唤醒页「重复次数」输入框原文：留空 / 0 = 不限。与计划中心同一个语义，同一份解析。
  std::string wake_repeat_count;

  // 唤醒页「唤醒定时器电源策略」结论（判断纯逻辑在 src/wake_policy.h，探测在
  // display_host 后台线程）。只在 UI 线程改写：进入唤醒页与电源状态变化时入队一次探测，
  // 结果经 kMsgDisplayResult 落地。level == Unknown 表示「还没查/没读到」，不等于正常。
  wake_policy::Advice wake_policy;

  SettingsState settings;
  ScreenshotPageState screenshot;
  ProgramHostState programs;
  PipelineUiState pipelines;
  ProgramsPageState programs_page;
  DisplayPageState display;
  BrightScheduleUi bright_schedule;
  IdleWatchState idle_watch;
  InputLockState input_lock;
  MetricsState metrics;
  KeyboardState keyboard;
  PlanPersistState plan_persist;

  // 计划列表本帧渲染出来的行 → (来源, id) 见 PlanCenterState::visible_rows。
  // 命中矩形与本表同为上一帧产物，点击时按下标取回即可定位到具体计划。

  // 内含 atomic / mutex / recursive_mutex，且 EditField 会持有指向本对象成员的
  // std::string*，禁止拷贝与移动。
  UiState() = default;
  UiState(const UiState&) = delete;
  UiState& operator=(const UiState&) = delete;
};

}  // namespace gui
