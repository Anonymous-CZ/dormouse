// 单元测试：远控双节奏（拉取间隔 + 上报间隔）的纯逻辑契约（cloud_poll_config.h）。
//
// 防的症状：
//   · 上报间隔把「最低 5 秒」写松（填 4 也收）—— 云端线程会按 4s 节奏持续打网络，
//     用户以为调小了省电，实际把服务器与本机流量一起放大；
//   · normalize 对越界值静默钳制而不是回退默认 —— 用户手改 config.toml 写 3，
//     重启后界面显示 60 但生效值仍是 3（或反之），「显示的」与「生效的」分家；
//   · next_cycle_sec 取大不取小 —— 上报 5s + 拉取 60s 时上报被积压到 60s，
//     「上报间隔」这个设置形同虚设。
// 这些错误在离屏截图与无硬件机器上都看不出来，只会表现为「设置改了没反应」。
#include <cstdio>
#include <string>

#include "cloud_poll_config.h"

namespace {

int g_fail = 0;

#define CHECK(cond, name)                                                     \
  do {                                                                        \
    if (cond) {                                                               \
      std::printf("[PASS] %s\n", name);                                       \
    } else {                                                                 \
      std::printf("[FAIL] %s\n", name);                                       \
      ++g_fail;                                                              \
    }                                                                         \
  } while (0)

void test_push_interval_parse() {
  int value = 0;
  CHECK(cloud_poll_config::parse_push_interval_sec("5", value) && value == 5,
        "上报间隔允许最小值 5 秒");
  CHECK(cloud_poll_config::parse_push_interval_sec("60", value) && value == 60,
        "上报间隔允许默认值 60");
  CHECK(cloud_poll_config::parse_push_interval_sec("3600", value) && value == 3600,
        "上报允许大整数");
  CHECK(!cloud_poll_config::parse_push_interval_sec("4", value),
        "上报间隔拒绝低于 5 秒");
  CHECK(!cloud_poll_config::parse_push_interval_sec("", value), "上报间隔拒绝空串");
  CHECK(!cloud_poll_config::parse_push_interval_sec("60.5", value), "上报间隔拒绝小数");
  CHECK(!cloud_poll_config::parse_push_interval_sec("abc", value), "上报间隔拒绝非数字");
  CHECK(!cloud_poll_config::parse_push_interval_sec("5 ", value),
        "上报间隔拒绝尾部空格（from_chars 要求消费全部字符）");
}

void test_push_interval_normalize() {
  CHECK(cloud_poll_config::normalize_push_interval_sec(60) == 60,
        "持久化上报间隔保留合法值");
  CHECK(cloud_poll_config::normalize_push_interval_sec(5) == 5,
        "持久化上报间隔保留最小值");
  CHECK(cloud_poll_config::normalize_push_interval_sec(0) ==
            cloud_poll_config::kDefaultPushIntervalSec &&
            cloud_poll_config::normalize_push_interval_sec(4) ==
                cloud_poll_config::kDefaultPushIntervalSec,
        "持久化上报间隔越界时回退默认值 60");
}

void test_next_cycle_takes_min() {
  CHECK(cloud_poll_config::next_cycle_sec(15, 60) == 15,
        "拉取 15s + 上报 60s 时按拉取节奏走");
  CHECK(cloud_poll_config::next_cycle_sec(60, 5) == 5,
        "拉取 60s + 上报 5s 时按上报节奏走（上报不被积压）");
  CHECK(cloud_poll_config::next_cycle_sec(10, 10) == 10, "两节奏相等时取该值");
  CHECK(cloud_poll_config::next_cycle_sec(86400, 5) == 5,
        "拉取放到最大时上报仍按自己的节奏走");
}

}  // namespace

int main() {
  test_push_interval_parse();
  test_push_interval_normalize();
  test_next_cycle_takes_min();
  if (g_fail == 0) {
    std::printf("\n全部测试通过\n");
  } else {
    std::printf("\n%d 项失败\n", g_fail);
  }
  return g_fail != 0;
}
