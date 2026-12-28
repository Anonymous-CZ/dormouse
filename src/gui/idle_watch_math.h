// 闲置检测的判定纯逻辑 + 活动可观测量的解析（不 include <windows.h>，可由
// test_idle_watch_math 独立链接回归）。
//
// 为什么单独成头：本功能是「时间到了就动用户的屏幕 / 会话」的操作，判定写错的方向都很难在
// 开发机上发现 ——
//   1) 「第一拍只建基线」写反 → 起倒计时的那次操作自我取消，息屏 / 锁屏永远不执行；
//   2) 把「探测不可用」当成「无活动」 → 静默降级：用户以为功能坏了，也没人知道静音视频的
//      兜底已经失效（因此 status_text 必须把降级如实写到界面上）；
//   3) 把「调低前的基线」无条件写回 → 覆盖用户在调低期间手动调过的亮度（因此要按容差比对
//      当前值，只写回仍属于我们的那几块屏）；
//   4) 节流写反 → 每拍起一个 powercfg 进程，本该「心跳上零开销」的开关变成持续烧 CPU。
// 与 monitor_off_countdown.h / power_remind.h 同一约定：只依赖标准库，判定与文案都在这里；
// GUI 侧（gui/idle_watch.cpp）只做「取时间戳、入队请求、执行动作、画状态行」。
#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "gui/monitor_off_countdown.h"

namespace gui {
namespace idle_watch_math {

// ───────────────────────── 动作 ─────────────────────────

enum class Action { Off = 0, Dim = 1, MonitorOff = 2, Lock = 3 };

inline constexpr int kActionCount = 4;
// 默认「调低全部显示器亮度」：它一动鼠标就恢复，误判的代价最小（详见 spec 的决策表）。
inline constexpr Action kDefaultAction = Action::Dim;

inline Action action_at(int index) {
  if (index < 0 || index >= kActionCount) return Action::Off;
  return static_cast<Action>(index);
}

// 落盘用的稳定 key（config.toml 的 idleAction）。
inline const char* action_key(Action action) {
  switch (action) {
    case Action::Dim: return "dim";
    case Action::MonitorOff: return "monitor_off";
    case Action::Lock: return "lock";
    case Action::Off: break;
  }
  return "off";
}

// 未知值一律退「关闭」：不认识的配置项宁可不动作，也不要替用户猜一个动作出来。
inline Action action_from_key(const std::string& key) {
  if (key == "dim") return Action::Dim;
  if (key == "monitor_off") return Action::MonitorOff;
  if (key == "lock") return Action::Lock;
  return Action::Off;
}

// 状态行 / 播报里的动作名。
inline const char* action_label(Action action) {
  switch (action) {
    case Action::Dim: return "调低亮度";
    case Action::MonitorOff: return "息屏";
    case Action::Lock: return "锁屏";
    case Action::Off: break;
  }
  return "关闭";
}

// 分段控件格子上的文案（比 action_label 短一档才放得下四格）。
inline const char* action_segment_label(Action action) {
  switch (action) {
    case Action::Dim: return "调低亮度";
    case Action::MonitorOff: return "息屏";
    case Action::Lock: return "锁屏";
    case Action::Off: break;
  }
  return "关闭";
}

// ───────────────────────── 时长（分钟） ─────────────────────────

inline constexpr int kDefaultMinutes = 10;
inline constexpr int kMinMinutes = 1;
inline constexpr int kMaxMinutes = 120;
// 0 = 关闭（这条是给手改配置文件的人一个显式关闭值，与 idleAction=off 等效）。
inline constexpr int kOffMinutes = 0;

// 只接受纯整数（容忍首尾空白）且落在 [kMinMinutes, kMaxMinutes]；其余一律 false，
// 调用方应 Toast 提示（0 / 负数 / 小数 / 非数字都不入库）。
inline bool parse_minutes(const std::string& text, int& minutes) {
  const size_t begin = text.find_first_not_of(" \t\r\n");
  if (begin == std::string::npos) return false;
  const size_t end = text.find_last_not_of(" \t\r\n");
  int value = 0;
  for (size_t i = begin; i <= end; ++i) {
    const char c = text[i];
    if (c < '0' || c > '9') return false;
    value = value * 10 + (c - '0');
    if (value > kMaxMinutes) return false;  // 越界即拒绝，顺带防溢出
  }
  if (value < kMinMinutes || value > kMaxMinutes) return false;
  minutes = value;
  return true;
}

// 读取可能被手改过的配置：<=0 → 关闭，>上限 → 钳到上限。
inline int normalize_minutes(int minutes) {
  if (minutes <= 0) return kOffMinutes;
  if (minutes > kMaxMinutes) return kMaxMinutes;
  return minutes;
}

// ───────────────────────── 调低目标（%） ─────────────────────────

inline constexpr int kDefaultDimPercent = 20;
inline constexpr int kMinDimPercent = 0;
inline constexpr int kMaxDimPercent = 50;  // 再高就不叫「调低」了，用户该选别的动作

inline bool parse_dim_percent(const std::string& text, int& percent) {
  const size_t begin = text.find_first_not_of(" \t\r\n");
  if (begin == std::string::npos) return false;
  const size_t end = text.find_last_not_of(" \t\r\n");
  int value = 0;
  for (size_t i = begin; i <= end; ++i) {
    const char c = text[i];
    if (c < '0' || c > '9') return false;
    value = value * 10 + (c - '0');
    if (value > kMaxDimPercent) return false;
  }
  if (value < kMinDimPercent) return false;
  percent = value;
  return true;
}

inline int normalize_dim_percent(int percent) {
  if (percent < kMinDimPercent) return kMinDimPercent;
  if (percent > kMaxDimPercent) return kMaxDimPercent;
  return percent;
}

// ───────────────────────── 倒计时窗口 ─────────────────────────

// 锁屏的反悔窗口 10 秒：误判锁屏要重输密码，代价比息屏大，因此窗口比息屏的 3 秒更长。
inline constexpr int64_t kLockCountdownMs = 10000;
// 「已取消锁屏」提示的展示时长（与息屏的 kMonitorOffHintMs 同款）。
inline constexpr int64_t kCancelledHintMs = 2500;

// 锁屏单独维护自己的判定类型。它仍然保留「第一拍建基线、输入取消优先于到期、32 位
// tick 用 != 比较」的语义，不能和息屏按钮的单按钮状态机共享枚举，否则两套行为会被
// 一次界面调整意外绑在一起。
enum class LockTick {
  Idle,
  EstablishBaseline,
  Wait,
  Cancel,
  Fire,
};

inline LockTick evaluate_countdown(bool pending, int64_t now_ms, int64_t deadline_ms,
                                   bool have_baseline, unsigned baseline_tick,
                                   unsigned current_tick) {
  if (!pending) return LockTick::Idle;
  if (!have_baseline) return LockTick::EstablishBaseline;
  if (current_tick != baseline_tick) return LockTick::Cancel;
  if (now_ms >= deadline_ms) return LockTick::Fire;
  return LockTick::Wait;
}

// ───────────────────────── 活动探测的节流 ─────────────────────────

// 普通探测（音频会话 / 系统忙）最短间隔。30 秒是「够快发现视频停了」与「一秒都不白花」的
// 折中：误判方向也安全 —— 探测间隔内一律不动作。
inline constexpr int64_t kProbeIntervalMs = 30000;
// 第 3 层（powercfg，需管理员权限、要起进程）的最短间隔：它是三层里唯一有真实开销的一层。
inline constexpr int64_t kPowerCfgIntervalMs = 120000;
// 探测在途超时。apply 槽是覆盖式的：探测请求被一次音量 / 亮度操作顶掉时结果永远不会回来，
// 没有这个超时，probing 会永久为真、功能静默失效（本工程最恨的那种缺陷）。
inline constexpr int64_t kProbeTimeoutMs = 15000;

struct ProbeInputs {
  bool probing = false;              // 探测在途
  int64_t probing_since_ms = 0;      // 本次探测的入队时刻（超时判据）
  int64_t last_probe_ms = 0;         // 上次入队时刻（0 = 从未）
  int64_t last_powercfg_ms = 0;      // 上次做第 3 层的时刻（0 = 从未）
  bool powercfg_available = true;    // 第 3 层是否仍可用（首次尝试失败后置 false）
  bool have_verdict = false;         // 是否已有一份结论
  bool verdict_active = false;       // 结论：检测到活动
  int64_t verdict_at_ms = 0;         // 结论时刻
};

struct ProbePlan {
  bool probe = false;          // 本拍是否应入队一次探测
  bool allow_powercfg = false; // 这次探测是否允许做第 3 层
};

inline bool probe_timed_out(int64_t probing_since_ms, int64_t now_ms) {
  if (probing_since_ms <= 0) return false;
  return now_ms - probing_since_ms >= kProbeTimeoutMs;
}

inline ProbePlan plan_probe(const ProbeInputs& in, int64_t now_ms) {
  ProbePlan plan;
  if (in.probing && !probe_timed_out(in.probing_since_ms, now_ms)) return plan;  // 在途不重入
  if (in.last_probe_ms > 0 && now_ms - in.last_probe_ms < kProbeIntervalMs) return plan;
  plan.probe = true;
  plan.allow_powercfg =
      in.powercfg_available &&
      (in.last_powercfg_ms <= 0 || now_ms - in.last_powercfg_ms >= kPowerCfgIntervalMs);
  return plan;
}

inline bool verdict_fresh(const ProbeInputs& in, int64_t now_ms) {
  if (!in.have_verdict) return false;
  return now_ms - in.verdict_at_ms < kProbeIntervalMs;
}

// 新鲜且「有活动」时才阻断动作：过期结论一律不作数（宁可不动，也不能拿 30 秒前的
// 结论去关用户的屏幕）。
inline bool verdict_blocks_action(const ProbeInputs& in, int64_t now_ms) {
  return verdict_fresh(in, now_ms) && in.verdict_active;
}

// ───────────────────────── powercfg /requests 输出解析 ─────────────────────────

inline std::string trim_ascii(const std::string& text) {
  const size_t begin = text.find_first_not_of(" \t\r\n");
  if (begin == std::string::npos) return std::string();
  const size_t end = text.find_last_not_of(" \t\r\n");
  return text.substr(begin, end - begin + 1);
}

inline bool ascii_equal_no_case(const std::string& a, const std::string& b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    char ca = a[i];
    char cb = b[i];
    if (ca >= 'a' && ca <= 'z') ca = static_cast<char>(ca - 'a' + 'A');
    if (cb >= 'a' && cb <= 'z') cb = static_cast<char>(cb - 'a' + 'A');
    if (ca != cb) return false;
  }
  return true;
}

// DISPLAY 段下是否有请求持有者。powercfg 对「该段无人持有」的输出是 `None.`，
// 段与段之间用空行分隔、段头形如 `DISPLAY:`。锁定 / 无权限时整段可能根本不存在，
// 这时返回 false —— 由调用方的 ok / 可用性标记去区分「无请求」与「没结论」。
inline bool display_section_has_requests(const std::string& output) {
  bool in_display = false;
  size_t pos = 0;
  while (pos <= output.size()) {
    size_t eol = output.find('\n', pos);
    std::string line = trim_ascii(output.substr(
        pos, eol == std::string::npos ? std::string::npos : eol - pos));
    pos = (eol == std::string::npos) ? output.size() + 1 : eol + 1;
    if (line.empty()) continue;
    if (line.back() == ':') {
      line.pop_back();
      in_display = ascii_equal_no_case(trim_ascii(line), "DISPLAY");
      continue;
    }
    if (!in_display) continue;
    if (ascii_equal_no_case(line, "None.")) continue;
    return true;
  }
  return false;
}

// ───────────────────────── 空闲判定与恢复 ─────────────────────────

inline bool is_idle(int64_t idle_ms, int minutes) {
  if (minutes <= 0) return false;  // 分钟为 0 = 关闭，永不到点
  return idle_ms >= static_cast<int64_t>(minutes) * 60000;
}

// 设备吸附容差：DDC 写完回读的百分比可能与我们请求的差 1~2 个点（0~255 位宽的固件、
// 自身有步进的固件），容差之外的差异只能是用户手动改过。
inline constexpr int kRestoreMatchTolerancePercent = 2;

// 「调低」写入落地的等待上限：写入被后续操作顶掉 / 设备无响应时不能让状态粘滞。
inline constexpr int64_t kDimSettleMs = 3000;

// 「调低前的基线」与「当前真值」比对，得出**可以写回**的屏（index → 百分比）。
//
// 规则：
//   · 当前值在我们下发的档位附近（±容差）→ 这块屏仍归我们管，写回基线；
//   · 当前值已被改成别的数 → 用户在调低期间手动调过，保持用户的值；
//   · 读不到真值（-1）→ 不动它（不猜）；
//   · 当前列表里没有这块屏（已拔）→ 跳过。
inline std::vector<std::pair<int, int>> restore_targets(
    const std::vector<std::pair<int, int>>& baseline, int dim_percent,
    const std::vector<std::pair<int, int>>& current) {
  std::vector<std::pair<int, int>> out;
  for (const auto& entry : baseline) {
    for (const auto& now : current) {
      if (now.first != entry.first) continue;
      if (now.second < 0) break;  // 读不到真值：不动它
      const int diff = now.second - dim_percent;
      if (diff >= -kRestoreMatchTolerancePercent && diff <= kRestoreMatchTolerancePercent) {
        out.push_back(entry);
      }
      break;
    }
  }
  return out;
}

// ───────────────────────── 状态行文案 ─────────────────────────

inline std::string format_idle(int64_t idle_ms) {
  if (idle_ms < 0) idle_ms = 0;
  const int64_t total_sec = idle_ms / 1000;
  const int64_t minutes = total_sec / 60;
  const int64_t seconds = total_sec % 60;
  if (minutes <= 0) return std::to_string(seconds) + " 秒";
  return std::to_string(minutes) + " 分 " + std::to_string(seconds) + " 秒";
}

struct StatusInputs {
  Action action = Action::Off;
  int minutes = kDefaultMinutes;
  int dim_percent = kDefaultDimPercent;
  int64_t idle_ms = 0;
  bool host_running = true;        // display_host 工作线程是否在跑
  bool remote_session = false;     // 远程桌面会话（本功能在 RDP 里一律不动作）
  bool probing = false;
  bool probe_active = false;       // 最近结论：有活动
  std::string probe_reason;        // 活动来源（如「chrome.exe 正在播放声音」）
  bool powercfg_available = true;  // 第 3 层可用性（false = 静音视频检测不可用）
  bool dimmed = false;
  bool countdown_pending = false;
  int countdown_remaining_sec = 0;
  bool cancelled_hint = false;
};

// 优先级（从上到下，先命中先返回）：不可用 → 关闭 → 远程会话 → 倒计时 → 取消提示 →
// 已调低 → 有活动 → 探测在途 → 等待中。第 3 层不可用时在末尾追加降级说明（除「关闭」档外）。
inline std::string status_text(const StatusInputs& in) {
  if (!in.host_running) return "检测不可用（当前运行模式没有后台探测线程）";
  if (in.action == Action::Off) return "未开启";
  // 远程桌面会话里本功能一律不动作（息屏 / 锁屏会把远程使用者挡在门外），如实说明，
  // 否则用户会以为「开着却没生效 = 坏了」。
  if (in.remote_session) return "远程桌面会话中不执行闲置动作";

  std::string line;
  if (in.countdown_pending) {
    line = std::to_string(in.countdown_remaining_sec) + " 秒后" +
           action_label(in.action) + "，任意键鼠输入即取消";
  } else if (in.cancelled_hint) {
    line = std::string("已取消") + action_label(in.action);
  } else if (in.dimmed) {
    line = "已调低亮度到 " + std::to_string(in.dim_percent) + "%（键鼠一动即恢复）";
  } else if (in.probe_active) {
    line = in.probe_reason.empty() ? std::string("检测到活动，暂不动作")
                                  : ("检测到 " + in.probe_reason + "，暂不动作");
  } else if (in.probing) {
    line = "正在确认是否闲置…";
  } else {
    line = "键鼠已闲置 " + format_idle(in.idle_ms) + "，达到 " +
           std::to_string(in.minutes) + " 分钟后" + action_label(in.action);
  }

  if (!in.powercfg_available && in.action != Action::Off) {
    line += "（静音视频检测不可用：powercfg 需要管理员权限）";
  }
  return line;
}

}  // namespace idle_watch_math
}  // namespace gui
