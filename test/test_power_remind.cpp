// 单元测试：计划执行前提醒的判定纯逻辑（src/power_remind.h）。
//
// 覆盖点（每一条错了都只在「真机上等一次计划到点」时才暴露）：
//   - 开关关闭 / 提前量 0（关闭）/ 提前量为负 -> 永不提醒；
//   - 已提醒过 -> 不再提醒（否则每秒一条，通知刷屏）；
//   - 已到点（due <= now）-> 不提醒（拍上该执行了，提醒已无意义）；
//   - 正好落在提前量边界（due - now == lead*1000）-> 提醒；多 1 毫秒 -> 不提醒；
//   - 剩余 1 毫秒 -> 仍提醒（心跳迟到时也要把「即将执行」喊出来）；
//   - 钳制与输入解析：手改配置写出 9999 / -5 不能把提醒窗口撑到覆盖整个计划周期。
#include <cstdio>
#include <string>

#include "power_remind.h"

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

using power_remind::kDefaultLeadSec;
using power_remind::kMaxLeadSec;
using power_remind::kMinLeadSec;
using power_remind::kOffLeadSec;
using power_remind::normalize_lead_sec;
using power_remind::parse_lead_sec;
using power_remind::should_remind;

constexpr int64_t kNow = 1000000;

// 常量本身是契约：默认 60 秒由产品需求钉死，改它等于改用户可见行为。
void test_constants() {
  CHECK(kDefaultLeadSec == 60, "默认提前量 60 秒");
  CHECK(kMinLeadSec == 5, "最小提前量 5 秒");
  CHECK(kMaxLeadSec == 600, "最大提前量 600 秒");
  CHECK(kOffLeadSec == 0, "0 表示关闭");
}

// 输入框文本 -> 秒数：接受 0（关闭）与 5~600 的整数，其余拒绝（调用方 Toast 且不入库）。
void test_parse_lead_sec() {
  int v = -1;
  CHECK(parse_lead_sec("0", v) && v == 0, "解析 0（关闭）成功");
  CHECK(parse_lead_sec("5", v) && v == 5, "解析下限 5 成功");
  CHECK(parse_lead_sec("60", v) && v == 60, "解析 60 成功");
  CHECK(parse_lead_sec("600", v) && v == 600, "解析上限 600 成功");
  CHECK(parse_lead_sec(" 90 ", v) && v == 90, "容忍首尾空格");
  CHECK(!parse_lead_sec("4", v), "低于下限拒绝");
  CHECK(!parse_lead_sec("601", v), "超过上限拒绝");
  CHECK(!parse_lead_sec("-5", v), "负数拒绝");
  CHECK(!parse_lead_sec("", v), "空串拒绝");
  CHECK(!parse_lead_sec("abc", v), "非数字拒绝");
  CHECK(!parse_lead_sec("60s", v), "带单位后缀拒绝");
  CHECK(!parse_lead_sec("99999999999999999999", v), "超长数字拒绝（不得抛异常）");
}

// 读取手改配置文件时的钳制：0/负数一律归为「关闭」，1~4 秒抬到下限，超上限截到 600。
void test_normalize_lead_sec() {
  CHECK(normalize_lead_sec(-5) == kOffLeadSec, "负数归为关闭");
  CHECK(normalize_lead_sec(0) == kOffLeadSec, "0 保持关闭");
  CHECK(normalize_lead_sec(1) == kMinLeadSec, "1 秒抬到下限");
  CHECK(normalize_lead_sec(5) == 5, "下限原样");
  CHECK(normalize_lead_sec(60) == 60, "正常值原样");
  CHECK(normalize_lead_sec(600) == 600, "上限原样");
  CHECK(normalize_lead_sec(601) == kMaxLeadSec, "超上限截到 600");
  CHECK(normalize_lead_sec(2147483647) == kMaxLeadSec, "INT_MAX 截到 600");
}

// 关闭态：开关关掉、提前量为 0 或负数，都必须永不提醒（否则用户关不掉）。
void test_disabled() {
  const int64_t due = kNow + 1000;
  CHECK(!should_remind(false, 60, due, kNow, false), "开关关闭不提醒");
  CHECK(!should_remind(true, 0, due, kNow, false), "提前量 0 不提醒");
  CHECK(!should_remind(true, -30, due, kNow, false), "提前量为负不提醒");
}

// 已提醒过：同一计划只喊一次（每秒一条会把通知刷屏并顶掉后面的提醒）。
void test_reminded_once() {
  CHECK(!should_remind(true, 60, kNow + 1000, kNow, true), "已提醒过不再提醒");
  CHECK(!should_remind(true, 60, kNow + 60000, kNow, true), "已提醒过恰好边界也不提醒");
}

// 已到点：该执行了，不再提醒（提醒只负责提前量窗口内那一次）。
void test_due_passed() {
  CHECK(!should_remind(true, 60, kNow, kNow, false), "正好到点不提醒");
  CHECK(!should_remind(true, 60, kNow - 1, kNow, false), "已过期不提醒");
  CHECK(!should_remind(true, 60, kNow - 60000, kNow, false), "过期很久不提醒");
}

// 提前量窗口：0 < due - now <= lead*1000 才提醒，边界必须精确。
void test_window_boundaries() {
  const int64_t lead_ms = 60 * 1000;
  CHECK(should_remind(true, 60, kNow + lead_ms, kNow, false), "正好等于提前量时提醒");
  CHECK(!should_remind(true, 60, kNow + lead_ms + 1, kNow, false), "超过提前量 1 毫秒不提醒");
  CHECK(should_remind(true, 60, kNow + lead_ms - 1, kNow, false), "提前量内 1 毫秒提醒");
  CHECK(should_remind(true, 60, kNow + 60000 / 2, kNow, false), "窗口内提醒");
  CHECK(should_remind(true, 60, kNow + 1, kNow, false), "剩 1 毫秒仍提醒");
  // 提前量 5 秒（下限）与 600 秒（上限）都要与配置一致
  CHECK(should_remind(true, 5, kNow + 5000, kNow, false), "5 秒提前量边界");
  CHECK(!should_remind(true, 5, kNow + 5001, kNow, false), "5 秒提前量外不提醒");
  CHECK(should_remind(true, 600, kNow + 600000, kNow, false), "600 秒提前量边界");
  CHECK(!should_remind(true, 600, kNow + 600001, kNow, false), "600 秒提前量外不提醒");
}

// 运行期真值：设置页写、调度线程读；写入同样钳制。
void test_runtime_values() {
  const bool saved_enabled = power_remind::remind_enabled();
  const int saved_lead = power_remind::remind_lead_sec();
  const bool saved_dry = power_remind::dry_run();

  CHECK(saved_enabled, "默认开启执行前提醒");
  CHECK(saved_lead == kDefaultLeadSec, "默认提前量 60 秒");
  CHECK(!saved_dry, "默认不是干跑（会真的执行电源动作）");

  power_remind::set_remind_enabled(false);
  CHECK(!power_remind::remind_enabled(), "关闭开关生效");
  power_remind::set_remind_enabled(true);

  power_remind::set_remind_lead_sec(120);
  CHECK(power_remind::remind_lead_sec() == 120, "写入 120 生效");
  power_remind::set_remind_lead_sec(9999);
  CHECK(power_remind::remind_lead_sec() == kMaxLeadSec, "写入超上限被钳制");
  power_remind::set_remind_lead_sec(-1);
  CHECK(power_remind::remind_lead_sec() == kOffLeadSec, "写入负数归为关闭");

  power_remind::set_dry_run(true);
  CHECK(power_remind::dry_run(), "干跑开关生效");
  power_remind::set_dry_run(false);

  // 恢复，避免影响同进程内其它断言
  power_remind::set_remind_enabled(saved_enabled);
  power_remind::set_remind_lead_sec(saved_lead);
  power_remind::set_dry_run(saved_dry);
}

}  // namespace

int main() {
  test_constants();
  test_parse_lead_sec();
  test_normalize_lead_sec();
  test_disabled();
  test_reminded_once();
  test_due_passed();
  test_window_boundaries();
  test_runtime_values();
  if (g_fail == 0) {
    std::printf("\n全部执行前提醒测试通过\n");
    return 0;
  }
  std::printf("\n%d 项执行前提醒测试失败\n", g_fail);
  return 1;
}
