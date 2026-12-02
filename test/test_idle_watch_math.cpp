// 单元测试：闲置检测判定纯逻辑（gui/idle_watch_math.h）。
// 覆盖点：动作解析（非法值必须退 Off）、时长/目标解析与钳制、探测节流与超时、
//         powercfg DISPLAY 段解析、恢复判据（含设备吸附容差）、状态行文案。
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

#include "gui/idle_watch_math.h"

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

using namespace gui::idle_watch_math;

// ── 动作与配置 ──

void test_action_roundtrip() {
  CHECK(action_from_key("dim") == Action::Dim, "dim 解析");
  CHECK(action_from_key("monitor_off") == Action::MonitorOff, "monitor_off 解析");
  CHECK(action_from_key("lock") == Action::Lock, "lock 解析");
  CHECK(action_from_key("off") == Action::Off, "off 解析");
  // 手改坏的值必须退「关闭」——不认识的值宁可不动作，也不能猜
  CHECK(action_from_key("dimm") == Action::Off, "非法值退 Off");
  CHECK(action_from_key("") == Action::Off, "空值退 Off");
  CHECK(std::string(action_key(Action::MonitorOff)) == "monitor_off", "key 反查");
  for (int i = 0; i < kActionCount; ++i) {
    CHECK(action_at(i) == static_cast<Action>(i), "下标反查与枚举同序");
  }
  CHECK(kDefaultAction == Action::Dim, "默认动作是调低亮度");
}

void test_parse_minutes() {
  int v = 0;
  CHECK(parse_minutes("10", v) && v == 10, "正常分钟");
  CHECK(parse_minutes(" 120 ", v) && v == 120, "容忍首尾空白");
  CHECK(!parse_minutes("0", v), "0 不是合法输入（关闭请用动作档）");
  CHECK(!parse_minutes("121", v), "超上限拒绝");
  CHECK(!parse_minutes("-1", v), "负数拒绝");
  CHECK(!parse_minutes("1.5", v), "小数拒绝");
  CHECK(!parse_minutes("abc", v), "非数字拒绝");
  CHECK(normalize_minutes(0) == 0, "0 规范化为关闭");
  CHECK(normalize_minutes(-5) == 0, "负数规范化为关闭");
  CHECK(normalize_minutes(999) == kMaxMinutes, "超上限钳制");
  CHECK(normalize_minutes(10) == 10, "正常值不动");
}

void test_parse_dim_percent() {
  int v = 0;
  CHECK(parse_dim_percent("20", v) && v == 20, "正常百分比");
  CHECK(parse_dim_percent("0", v) && v == 0, "0 合法（全黑背光）");
  CHECK(parse_dim_percent("50", v) && v == 50, "上限合法");
  CHECK(!parse_dim_percent("51", v), "超上限拒绝");
  CHECK(!parse_dim_percent("", v), "空串拒绝");
  CHECK(normalize_dim_percent(-1) == kMinDimPercent, "负数钳到下限");
  CHECK(normalize_dim_percent(80) == kMaxDimPercent, "超限钳到上限");
}

// ── 探测节流 ──

void test_probe_throttle() {
  ProbeInputs in;
  in.powercfg_available = true;
  ProbePlan p = plan_probe(in, 100000);
  CHECK(p.probe, "从未探测过 → 立刻探测");
  CHECK(p.allow_powercfg, "从未做过第 3 层 → 允许");

  in.last_probe_ms = 100000;
  in.last_powercfg_ms = 100000;
  CHECK(!plan_probe(in, 100000 + kProbeIntervalMs - 1).probe, "间隔未到不探测");
  p = plan_probe(in, 100000 + kProbeIntervalMs);
  CHECK(p.probe, "间隔到了就探测");
  CHECK(!p.allow_powercfg, "第 3 层要等更长的间隔");

  p = plan_probe(in, 100000 + kPowerCfgIntervalMs);
  CHECK(p.probe && p.allow_powercfg, "第 3 层间隔到了");

  in.probing = true;
  CHECK(!plan_probe(in, 100000 + kPowerCfgIntervalMs).probe, "探测在途不重复入队");

  in.probing = false;
  in.powercfg_available = false;
  CHECK(!plan_probe(in, 100000 + kPowerCfgIntervalMs).allow_powercfg,
        "第 3 层被判不可用后不再尝试");
}

void test_probe_timeout() {
  CHECK(probe_timed_out(100000, 100000 + kProbeTimeoutMs - 1) == false, "未超时");
  CHECK(probe_timed_out(100000, 100000 + kProbeTimeoutMs) == true, "超时视为丢失");
  CHECK(probe_timed_out(0, 1) == false, "没有在途（0）不算超时");
}

void test_verdict() {
  ProbeInputs in;
  in.have_verdict = true;
  in.verdict_active = true;
  in.verdict_at_ms = 100000;
  CHECK(verdict_fresh(in, 100000 + kProbeIntervalMs - 1), "结论新鲜");
  CHECK(!verdict_fresh(in, 100000 + kProbeIntervalMs), "结论过期");
  CHECK(verdict_blocks_action(in, 110000), "新鲜且有活动 → 阻断动作");
  in.verdict_active = false;
  CHECK(!verdict_blocks_action(in, 110000), "无活动不阻断");
  in.have_verdict = false;
  CHECK(!verdict_blocks_action(in, 100000), "没有结论不阻断（由调用方按 fail-safe 处理）");
}

// ── powercfg 输出解析 ──

void test_display_section_parser() {
  const std::string none_only =
      "DISPLAY:\nNone.\n\nSYSTEM:\nNone.\n\nAWAYMODE:\nNone.\n";
  CHECK(!display_section_has_requests(none_only), "全 None. 视为无请求");

  const std::string with_video =
      "SYSTEM:\nNone.\n\nDISPLAY:\n[PROCESS] \\Device\\HarddiskVolume3\\chrome.exe\n"
      "Video playback\n\nAWAYMODE:\nNone.\n";
  CHECK(display_section_has_requests(with_video), "DISPLAY 段有请求");

  CHECK(!display_section_has_requests(""), "空输出视为无请求");
  CHECK(!display_section_has_requests("此命令需要管理员权限"), "无段头视为无结论（返回 false）");

  const std::string lower = "display:\r\nnone.\r\n";
  CHECK(!display_section_has_requests(lower), "小写段头与 CRLF 同样识别");

  const std::string empty_display_then_system =
      "DISPLAY:\n\nSYSTEM:\n[PROCESS] \\Device\\x\\svc.exe\n";
  CHECK(!display_section_has_requests(empty_display_then_system),
        "DISPLAY 段为空时不被 SYSTEM 段污染");
}

// ── 空闲判定与恢复 ──

void test_is_idle() {
  CHECK(!is_idle(599999, 10), "差 1ms 不算到点");
  CHECK(is_idle(600000, 10), "正好到点");
  CHECK(is_idle(999999, 10), "超过阈值");
  CHECK(!is_idle(999999, 0), "分钟为 0（关闭）时永不到点");
}

void test_restore_targets() {
  const std::vector<std::pair<int, int>> baseline = {{0, 80}, {1, 45}, {2, 100}};
  // 屏 0：仍是我们下发的 20%（容差 0）→ 写回 80
  // 屏 1：用户手动改成了 90 → 保持用户的值
  // 屏 2：设备吸附成 21%（容差 1）→ 仍写回 100
  const std::vector<std::pair<int, int>> current = {{0, 20}, {1, 90}, {2, 21}};
  const auto targets = restore_targets(baseline, 20, current);
  CHECK(targets.size() == 2, "只写回仍属于我们的两块屏");
  CHECK(targets[0].first == 0 && targets[0].second == 80, "屏 0 写回基线");
  CHECK(targets[1].first == 2 && targets[1].second == 100, "屏 2 容忍设备吸附");

  // 读不到真值（-1）的屏不动它
  const std::vector<std::pair<int, int>> unknown = {{0, -1}, {1, 90}, {2, 20}};
  const auto t2 = restore_targets(baseline, 20, unknown);
  CHECK(t2.size() == 1 && t2[0].first == 2, "读不到真值的屏不写回");

  // 屏被拔掉（current 里没有）→ 跳过
  const std::vector<std::pair<int, int>> gone = {{0, 20}};
  const auto t3 = restore_targets(baseline, 20, gone);
  CHECK(t3.size() == 1 && t3[0].first == 0, "已拔掉的屏跳过");

  CHECK(restore_targets({}, 20, current).empty(), "空基线不产生写回");
}

// ── 状态行文案 ──

void test_status_text() {
  StatusInputs in;
  in.action = Action::Off;
  CHECK(status_text(in) == "未开启", "关闭档文案");

  in.action = Action::Dim;
  in.minutes = 10;
  in.dim_percent = 20;
  in.idle_ms = 192000;
  CHECK(status_text(in) == "键鼠已闲置 3 分 12 秒，达到 10 分钟后调低亮度", "等待中文案");

  in.countdown_pending = true;
  in.countdown_remaining_sec = 7;
  in.action = Action::Lock;
  CHECK(status_text(in) == "7 秒后锁屏，任意键鼠输入即取消", "锁屏倒计时文案");

  in.countdown_pending = false;
  in.cancelled_hint = true;
  CHECK(status_text(in) == "已取消锁屏", "取消提示文案");

  in.cancelled_hint = false;
  in.action = Action::Dim;
  in.dimmed = true;
  CHECK(status_text(in) == "已调低亮度到 20%（键鼠一动即恢复）", "调低中文案");

  in.dimmed = false;
  in.probing = true;
  CHECK(status_text(in) == "正在确认是否闲置…", "探测在途文案");

  in.probing = false;
  in.probe_active = true;
  in.probe_reason = "chrome.exe 正在播放声音";
  CHECK(status_text(in) == "检测到 chrome.exe 正在播放声音，暂不动作", "有活动文案");

  in.probe_active = false;
  in.probe_reason.clear();
  in.powercfg_available = false;
  const std::string degraded = status_text(in);
  CHECK(degraded.find("静音视频检测不可用") != std::string::npos,
        "第 3 层不可用时如实提示");

  in.powercfg_available = true;
  in.remote_session = true;
  CHECK(status_text(in) == "远程桌面会话中不执行闲置动作", "远程会话文案");
  in.remote_session = false;

  in.host_running = false;
  CHECK(status_text(in) == "检测不可用（当前运行模式没有后台探测线程）", "工作线程没起来");

  CHECK(format_idle(0) == "0 秒", "格式化 0");
  CHECK(format_idle(45000) == "45 秒", "格式化 45 秒");
  CHECK(format_idle(600000) == "10 分 0 秒", "格式化 10 分");
}

}  // namespace

int main() {
  test_action_roundtrip();
  test_parse_minutes();
  test_parse_dim_percent();
  test_probe_throttle();
  test_probe_timeout();
  test_verdict();
  test_display_section_parser();
  test_is_idle();
  test_restore_targets();
  test_status_text();
  if (g_fail == 0) {
    std::printf("\n全部闲置检测判定测试通过\n");
    return 0;
  }
  std::printf("\n%d 项闲置检测判定测试失败\n", g_fail);
  return 1;
}
