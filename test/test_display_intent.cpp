// 单元测试：在途本地意图（乐观值）的解锁规则（gui/display_intent.h）。
//
// 为什么要单独钉死这条规则：滑块「松手后先跳回旧值、结果回来再跳回新值」的抽搐，
// 根因就是「比用户意图更旧的数据（面板每次弹出都会先发一轮真值刷新，逐屏亮度走
// DDC/WMI 要数百毫秒）盖掉了本地值」。规则写错的方向有两个，都会退化回抽搐或反向
// 卡死，且都只能在真机上手感验证：
//   ① 解锁太宽（例如只看「有结果回来就解锁」）→ 过期刷新照样把滑块拉回去；
//   ② 解锁太严（例如只在「本次下发的 apply 结果」到达时解锁）→ 结果槽被合并/丢弃时
//      覆盖永久生效，滑块再也不跟随设备真值。
// 这里覆盖点：未建立覆盖时取真值、全部屏/单屏的覆盖面判定、seq=0（请求被丢弃）
// 不建立覆盖、过期结果不解锁、本次结果与更晚的请求都能解锁、clear 复位。
#include <cstdio>

#include "gui/display_intent.h"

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

using gui::display_intent::begin;
using gui::display_intent::clear;
using gui::display_intent::masks;
using gui::display_intent::Pending;
using gui::display_intent::settle;
using gui::display_intent::shown_value;

// 未建立覆盖：一切显示点都取设备真值，且任何结果都不该改变什么。
void test_inactive() {
  Pending p;
  CHECK(!p.active, "默认不活跃");
  CHECK(shown_value(p, 45) == 45, "不活跃时取设备真值");
  CHECK(!masks(p, -1) && !masks(p, 0) && !masks(p, 3), "不活跃时不覆盖任何屏");
  settle(p, 999);
  CHECK(!p.active, "不活跃时 settle 无副作用");
}

// 已下发、等结果：显示本地目标值，且不再被设备真值（含已过期的刷新结果）改写。
void test_hold_local_value() {
  Pending p;
  begin(p, 5, 70, -1);
  CHECK(p.active && p.seq == 5 && p.value == 70, "begin 记录序号与目标值");
  CHECK(shown_value(p, 45) == 70, "在途时显示本地目标值而不是设备真值");
  CHECK(masks(p, -1) && masks(p, 0) && masks(p, 7), "全部屏下发覆盖所有屏的显示");
}

// 单屏下发只覆盖那一块屏：其余屏的行仍显示各自的设备真值。
void test_single_monitor_scope() {
  Pending p;
  begin(p, 9, 30, 1);
  CHECK(masks(p, 1), "目标屏被覆盖");
  CHECK(!masks(p, 0) && !masks(p, 2), "其它屏不受影响");
}

// seq == 0：后台执行器没起来，请求根本没被接受。此时建立覆盖会让滑块被永久钉住
// （永远不会有结果回来解锁），必须忽略。
void test_rejected_request_does_not_mask() {
  Pending p;
  begin(p, 0, 88, -1);
  CHECK(!p.active, "seq=0 不建立覆盖");
  CHECK(shown_value(p, 45) == 45, "seq=0 时仍显示设备真值");
}

// 解锁规则：只有产生于本次下发之后的结果才解锁。
void test_settle_rules() {
  Pending p;
  begin(p, 100, 70, -1);

  settle(p, 99);  // 用户拖动之前发出的那次刷新 —— 正是抽搐的来源
  CHECK(p.active && shown_value(p, 45) == 70, "过期结果不解锁");
  settle(p, 1);
  CHECK(p.active, "更早的结果同样不解锁");

  settle(p, 100);  // 本次下发的 apply 结果
  CHECK(!p.active, "本次下发的结果解锁");

  begin(p, 100, 70, -1);
  settle(p, 101);  // 下发之后又发出的刷新（读到的是下发后的真值）
  CHECK(!p.active, "更晚的请求解锁，避免结果被合并丢弃时永久卡住");

  begin(p, 100, 70, -1);
  clear(p);
  CHECK(!p.active && p.seq == 0 && p.value == 0 && p.monitor_index == -1, "clear 完全复位");
}

// 覆盖期间新的下发（用户在结果回来之前又拖了一次）：新序号生效，旧结果的解锁能力
// 自然失效（旧序号更小，不会解锁新覆盖）。
void test_newer_intent_wins() {
  Pending p;
  begin(p, 10, 40, -1);
  begin(p, 12, 60, -1);
  settle(p, 10);
  CHECK(p.active && shown_value(p, 40) == 60, "旧序号结果不解除新的覆盖");
  settle(p, 12);
  CHECK(!p.active, "新序号结果解锁");
}

}  // namespace

int main() {
  test_inactive();
  test_hold_local_value();
  test_single_monitor_scope();
  test_rejected_request_does_not_mask();
  test_settle_rules();
  test_newer_intent_wins();
  if (g_fail == 0) {
    std::printf("\n全部在途意图测试通过\n");
    return 0;
  }
  std::printf("\n%d 项在途意图测试失败\n", g_fail);
  return 1;
}
