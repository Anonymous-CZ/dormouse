// 单元测试：定时唤醒后保持清醒的判定纯逻辑（src/wake_keepawake.h）。
//
// 覆盖点（每一条都是「跑一次看起来正常、换台机器/换个操作顺序就失效」的契约）：
//   - 0 = 关闭：到点也绝不启动窗口（用户明确关掉的行为不能被悄悄打开）；
//   - 启动时冻结 until_ms：窗口长度不因后续改设置而漂移/延长，只影响下一次唤醒；
//   - 已激活时重复一拍不得再次 Start（否则每拍都会把窗口往后推，机器永远不睡）；
//   - **fired 变 false 后仍必须 Stop**：RTC 句柄在 due+60s 被回收，而窗口有 10 分钟，
//     若 Stop 也要求 fired，就会出现「一直阻止睡眠」的粘滞态；
//   - now == until_ms 视为已结束（与 power_countdown 的 now >= deadline 同款边界）；
//   - 剩余秒数向上取整（刚启动显示 600 秒而不是 599）；
//   - 非法/越界输入一律不入库（parse 返回 false），手改配置写出离谱值只被钳制不掉异常。
#include <cstdio>
#include <string>

#include "wake_keepawake.h"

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

using wake_keepawake::evaluate;
using wake_keepawake::is_active;
using wake_keepawake::kDefaultMinutes;
using wake_keepawake::kMaxMinutes;
using wake_keepawake::kOffMinutes;
using wake_keepawake::normalize_minutes;
using wake_keepawake::parse_minutes;
using wake_keepawake::remaining_seconds;
using wake_keepawake::Tick;
using wake_keepawake::Window;

constexpr int64_t kNow = 1000000;
constexpr int64_t kTenMinMs = 10 * 60 * 1000;

// 常量本身是契约：默认 10 分钟由产品需求钉死，改它等于改用户可见行为。
void test_constants() {
  CHECK(kDefaultMinutes == 10, "默认时长为 10 分钟");
  CHECK(kMaxMinutes == 720, "上限为 720 分钟（12 小时）");
  CHECK(kOffMinutes == 0, "0 表示关闭");
}

// 输入框文本 -> 分钟数：只接受纯整数，越界/非数字/负数一律拒绝（调用方 Toast 且不入库）。
void test_parse_minutes() {
  int v = -1;
  CHECK(parse_minutes("0", v) && v == 0, "解析 0 成功");
  CHECK(parse_minutes("10", v) && v == 10, "解析 10 成功");
  CHECK(parse_minutes("720", v) && v == 720, "解析上限 720 成功");
  CHECK(parse_minutes(" 15 ", v) && v == 15, "容忍首尾空格");
  CHECK(!parse_minutes("721", v), "超过上限拒绝");
  CHECK(!parse_minutes("-5", v), "负数拒绝");
  CHECK(!parse_minutes("", v), "空串拒绝");
  CHECK(!parse_minutes("abc", v), "非数字拒绝");
  CHECK(!parse_minutes("10.5", v), "小数拒绝");
  CHECK(!parse_minutes("10m", v), "带单位后缀拒绝");
  CHECK(!parse_minutes("99999999999999999999", v), "超长数字拒绝（不得抛异常）");
}

// 读取手改配置文件时的钳制：不抛异常、不产生负数或超大值。
void test_normalize_minutes() {
  CHECK(normalize_minutes(-5) == 0, "负数钳成 0");
  CHECK(normalize_minutes(0) == 0, "0 保持 0");
  CHECK(normalize_minutes(7) == 7, "正常值原样");
  CHECK(normalize_minutes(720) == 720, "上限原样");
  CHECK(normalize_minutes(721) == 720, "超上限钳到 720");
  CHECK(normalize_minutes(2147483647) == 720, "INT_MAX 钳到 720");
}

// 未触发：什么都不做（包括用户把时长设成 0/负数时永不启动）。
void test_no_start_without_fire() {
  Window w;
  CHECK(evaluate(false, 10, kNow, w) == Tick::None, "未触发不判定");
  CHECK(!w.active, "未触发不激活窗口");
  CHECK(!is_active(w, kNow), "未激活时 is_active 为 false");
  CHECK(remaining_seconds(w, kNow) == 0, "未激活时剩余秒数为 0");
}

void test_disabled_never_starts() {
  Window w;
  CHECK(evaluate(true, kOffMinutes, kNow, w) == Tick::None, "时长为 0 时到点也不启动");
  CHECK(!w.active, "关闭态不激活窗口");
  CHECK(evaluate(true, -3, kNow, w) == Tick::None, "时长为负同样不启动");
  CHECK(!w.active, "负时长不激活窗口");
}

// 启动：冻结 until_ms，且只 Start 一次。
void test_start_and_freeze() {
  Window w;
  CHECK(evaluate(true, 10, kNow, w) == Tick::Start, "到点启动");
  CHECK(w.active, "启动后窗口激活");
  CHECK(w.until_ms == kNow + kTenMinMs, "到期时刻 = now + 时长");

  // 窗口内的后续每一拍都只回 None：重复 Start 会把结束时刻不断后推（机器永不睡）。
  CHECK(evaluate(true, 10, kNow + 500, w) == Tick::None, "窗口内重复一拍不再 Start");
  CHECK(w.until_ms == kNow + kTenMinMs, "窗口内重复一拍不改结束时刻");
  CHECK(evaluate(false, 10, kNow + 1000, w) == Tick::None, "RTC 句柄回收后窗口内仍为 None");
  CHECK(w.until_ms == kNow + kTenMinMs, "句柄回收不影响结束时刻");

  // 改设置（10 -> 60）不得延长在途窗口，只影响下一次唤醒。
  CHECK(evaluate(true, 60, kNow + 2000, w) == Tick::None, "改设置不重算在途窗口");
  CHECK(w.until_ms == kNow + kTenMinMs, "改设置不延长在途窗口");
  CHECK(remaining_seconds(w, kNow) == 600, "刚启动剩余 600 秒（向上取整）");
}

// 结束：到点必须 Stop，且 Stop 不依赖 fired（RTC 句柄早在 due+60s 就被回收了）。
void test_stop() {
  Window w;
  evaluate(true, 10, kNow, w);
  CHECK(evaluate(true, 10, kNow + kTenMinMs - 1, w) == Tick::None, "到期前一毫秒仍保持");
  CHECK(is_active(w, kNow + kTenMinMs - 1), "到期前一毫秒算激活");
  CHECK(evaluate(false, 10, kNow + kTenMinMs, w) == Tick::Stop, "到期即 Stop（fired 已为 false）");
  CHECK(!w.active, "Stop 后窗口失活");
  CHECK(w.until_ms == 0, "Stop 后清空结束时刻");
  CHECK(!is_active(w, kNow + kTenMinMs), "now == until 视为已结束");
  CHECK(remaining_seconds(w, kNow + kTenMinMs) == 0, "Stop 后剩余秒数为 0");

  // 幂等：结束后再拍若干次仍是 None，不能反复调 Stop。
  CHECK(evaluate(false, 10, kNow + kTenMinMs + 500, w) == Tick::None, "结束后再拍为 None");
  CHECK(evaluate(true, 10, kNow + kTenMinMs + 500, w) == Tick::Start, "下一次唤醒可再次启动");
  CHECK(w.until_ms == kNow + kTenMinMs + 500 + kTenMinMs, "再次启动按新起点计时");
}

// 剩余秒数：向上取整，未激活/已结束均为 0。
void test_remaining_seconds() {
  Window w;
  CHECK(remaining_seconds(w, kNow) == 0, "未激活为 0");
  evaluate(true, 10, kNow, w);
  CHECK(remaining_seconds(w, kNow) == 600, "整分钟向上取整");
  CHECK(remaining_seconds(w, kNow + 999) == 600, "少一毫秒仍取整为 600");
  CHECK(remaining_seconds(w, kNow + 1000) == 599, "过一秒减一秒");
  CHECK(remaining_seconds(w, kNow + kTenMinMs - 1) == 1, "剩一毫秒也算一秒");
  CHECK(remaining_seconds(w, kNow + kTenMinMs) == 0, "到点为 0");
  CHECK(remaining_seconds(w, kNow + kTenMinMs + 60000) == 0, "过期钳成 0");
}

// 运行期默认时长：设置页写、调度线程读；写入同样钳制。
void test_default_minutes_runtime() {
  const int saved = wake_keepawake::default_minutes();
  CHECK(saved == kDefaultMinutes, "初始即默认 10 分钟");
  wake_keepawake::set_default_minutes(30);
  CHECK(wake_keepawake::default_minutes() == 30, "写入 30 生效");
  wake_keepawake::set_default_minutes(9999);
  CHECK(wake_keepawake::default_minutes() == kMaxMinutes, "写入超上限被钳制");
  wake_keepawake::set_default_minutes(-1);
  CHECK(wake_keepawake::default_minutes() == 0, "写入负数钳成关闭");
  wake_keepawake::set_default_minutes(saved);
  CHECK(wake_keepawake::default_minutes() == kDefaultMinutes, "恢复默认值");
}

}  // namespace

int main() {
  test_constants();
  test_parse_minutes();
  test_normalize_minutes();
  test_no_start_without_fire();
  test_disabled_never_starts();
  test_start_and_freeze();
  test_stop();
  test_remaining_seconds();
  test_default_minutes_runtime();
  if (g_fail == 0) {
    std::printf("\n全部唤醒后保持清醒测试通过\n");
    return 0;
  }
  std::printf("\n%d 项唤醒后保持清醒测试失败\n", g_fail);
  return 1;
}
