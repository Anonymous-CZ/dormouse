// 单元测试：Hinnant 日期往返、定点解析、设备认证码、SHA-256/HMAC 测试向量。
// 编译：cmake -DHIBERNATE_CTL_BUILD_TESTS=ON ... 后运行 build/test_timeutil
#include <cstdio>
#include <cstring>
#include <string>

#include "cloud_poll_config.h"
#include "crypto.h"
#include "device_auth.h"
#include "gui/scroll_math.h"
#include "http_client.h"
#include "timeutil.h"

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

// RFC 4231 测试向量 1：HMAC-SHA256
// key = 0x0b x 20，msg = "Hi There"
void test_hmac_rfc4231() {
  std::string key(20, static_cast<char>(0x0b));
  std::string msg = "Hi There";
  std::string got = crypto::hmac_sha256_hex(key, msg);
  CHECK(got == "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7",
        "HMAC-SHA256 RFC4231#1");
}

// RFC 4231 测试向量 2：key = "Jefe"，msg = "what do ya want for nothing?"
void test_hmac_rfc4231_2() {
  std::string got = crypto::hmac_sha256_hex("Jefe", "what do ya want for nothing?");
  CHECK(got == "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843",
        "HMAC-SHA256 RFC4231#2");
}

void test_sha256_empty() {
  std::string got = crypto::sha256_hex("");
  CHECK(got == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
        "SHA-256(empty)");
}

// 往返：任意 epoch + 偏移 → 墙钟 → epoch 应回到原值（秒级对齐）。
void test_hinnant_roundtrip() {
  const int64_t cases[][2] = {
      {0, 0},
      {0, 8 * 3600000},
      {1700000000000LL, 8 * 3600000LL},
      {1735689600000LL, 0},            // 2025-01-01T00:00:00Z
      {1767225599000LL, -5 * 3600000}, // 2026 年某刻（东五区）
      {951782400000LL, 8 * 3600000LL},
  };
  bool all_ok = true;
  for (const auto& c : cases) {
    int64_t ep = c[0];
    int64_t off = c[1];
    timeutil::Wall w = timeutil::epoch_ms_to_wall(ep, off);
    int64_t back = timeutil::wall_to_epoch_ms(w, off);
    // 秒级对齐：往返误差应 < 1000ms
    if (back < ep - 1000 || back > ep + 1000) all_ok = false;
  }
  CHECK(all_ok, "Hinnant 往返对齐（6 组用例）");
}

// 已知点：1970-01-01T00:00:00+08:00 应为 1970-01-01 08:00:00 本地。
void test_hinnant_known_point() {
  timeutil::Wall w = timeutil::epoch_ms_to_wall(0, 8 * 3600000LL);
  CHECK(w.y == 1970 && w.mo == 1 && w.d == 1 && w.h == 8 && w.mi == 0 && w.s == 0,
        "epoch 0 @ +08:00 = 1970-01-01 08:00:00");
}

// 定点解析："23:30" 今天 23:30（若已过则明天）。
void test_resolve_at() {
  int64_t now = timeutil::wall_to_epoch_ms(
      timeutil::Wall{2026, 8, 27, 10, 0, 0}, 0);
  int64_t due = timeutil::resolve_at("10:30", now, 0);
  CHECK(due == now + 30 * 60000, "resolve_at 当天 HH:MM");
  due = timeutil::resolve_at("09:00", now, 0);
  CHECK(due == now + 23 * 3600 * 1000, "resolve_at 已过 → 明天");
}

void test_device_code() {
  std::string normalized = device_auth::normalize_code(" dc-7x2k-m4qa-9yef-3bt8 ");
  CHECK(normalized == "DC7X2KM4QA9YEF3BT8", "设备码去连字符并转大写");
  CHECK(device_auth::is_valid_code(normalized), "设备码接受合法 DC 认证码");
  CHECK(!device_auth::is_valid_code("HC7X2KM4QA9YEF3BT8"), "设备码拒绝旧 HC 前缀");
  CHECK(!device_auth::is_valid_code("DC7X2KM4QA9YEF3BT81"), "设备码拒绝错误长度");
  CHECK(!device_auth::is_valid_code("DC7X2KM4QA9YEF3BTO"), "设备码拒绝非法字符 O");
}

  void test_cloud_poll_interval() {
    int value = 0;
    CHECK(cloud_poll_config::parse_interval_sec("10", value) && value == 10,
      "轮询间隔允许最小值 10 秒");
    CHECK(cloud_poll_config::parse_interval_sec("15", value) && value == 15,
      "轮询间隔允许普通整数");
    CHECK(!cloud_poll_config::parse_interval_sec("9", value),
      "轮询间隔拒绝低于 10 秒");
    CHECK(!cloud_poll_config::parse_interval_sec("10.5", value),
      "轮询间隔拒绝小数");
    CHECK(!cloud_poll_config::parse_interval_sec("abc", value),
      "轮询间隔拒绝非数字");
    CHECK(cloud_poll_config::normalize_interval_sec(30) == 30,
      "持久化轮询间隔保留合法值");
    CHECK(cloud_poll_config::normalize_interval_sec(0) == 15 &&
      cloud_poll_config::normalize_interval_sec(9) == 15,
      "持久化轮询间隔非法时回退默认值");
  }

  void test_rpc_http_status() {
    CHECK(http_client::is_success_http_status(204),
      "RPC accepts empty 204 success response");
    CHECK(http_client::is_success_http_status(200),
      "RPC accepts JSON 200 success response");
    CHECK(!http_client::is_success_http_status(401),
      "RPC rejects unauthorized response");
    CHECK(!http_client::is_success_http_status(403),
      "RPC rejects forbidden response");
    CHECK(!http_client::is_success_http_status(404),
      "RPC rejects missing endpoint response");
  }

  void test_rpc_base_url() {
    CHECK(http_client::rpc_base_url("https://project.supabase.co") ==
      "https://project.supabase.co/rest/v1/rpc/",
      "裸 Supabase 项目 URL 补全 RPC 路径");
    CHECK(http_client::rpc_base_url("https://project.supabase.co/") ==
      "https://project.supabase.co/rest/v1/rpc/",
      "带尾斜杠的项目 URL 补全 RPC 路径");
    CHECK(http_client::rpc_base_url("https://project.supabase.co/rest/v1/rpc") ==
      "https://project.supabase.co/rest/v1/rpc/",
      "完整 RPC 基址不重复拼接路径");
    CHECK(http_client::rpc_base_url("https://project.supabase.co/rest/v1/rpc/") ==
      "https://project.supabase.co/rest/v1/rpc/",
      "带尾斜杠的 RPC 基址不重复拼接路径");
  }

  void test_settings_scroll_bounds() {
    constexpr float content_cursor_y = 736.0f;
    constexpr float viewport_bottom = 680.0f;
    CHECK(gui::scroll_math::content_bottom(content_cursor_y) == content_cursor_y,
      "settings content bottom keeps unscrolled layout coordinate");
    CHECK(gui::scroll_math::max_scroll(
      gui::scroll_math::content_bottom(content_cursor_y), viewport_bottom) == 56.0f,
      "settings scroll maximum is independent of current scroll offset");
  }

}  // namespace

void test_volume_delivery() {
  using Json = nlohmann::json;
  using http_client::confirms_receipt;
  CHECK(!confirms_receipt(nullptr, "a"), "empty acknowledgment is not a receipt");
  CHECK(!confirms_receipt({{"command_id", "b"}, {"status", "expired"}}, "a"), "wrong ID is rejected");
  CHECK(!confirms_receipt({{"command_id", "a"}, {"status", "queued"}}, "a"), "nonterminal receipt is rejected");
  CHECK(confirms_receipt({{"command_id", "a"}, {"status", "failed"}}, "a"), "authoritative terminal result ends retries");
  CHECK(confirms_receipt({{"command_id", "a"}, {"status", "expired"}}, "a"), "server expiry ends retries");
  CHECK(confirms_receipt({{"command_id", "a"}, {"status", "unknown"}}, "a"), "explicit unknown result confirmed");
  Json disk = {{"receipts", Json::object()}};
  Json session = disk;
  int writes = 0, calls = 0;
  int fail_on = 0;
  auto save = [&](const Json& next) {
    if (++writes == fail_on) return false;
    disk = next;
    return true;
  };
  auto set = [&](int level) { ++calls; return level == 37; };
  auto deliver = [&](const std::string& id, const Json& command, int64_t expires = 200) {
    return http_client::process_volume_delivery(session, command, id, expires, [] { return 100; }, save, set);
  };
  Json good = {{"command", "volume_set"}, {"payload", {{"level", 37}}}};
  fail_on = 1;
  CHECK(!deliver("a", good) && calls == 0, "storage failure blocks execution");
  CHECK(deliver("a", good) && calls == 1 && disk["receipts"]["a"]["status"] == "succeeded",
        "successful absolute volume persists the receipt");
  session = disk;
  CHECK(deliver("a", good) && calls == 1 && disk["receipts"]["a"]["status"] == "succeeded",
        "server redelivery after restart does not repeat the operation");
  CHECK(deliver("b", good, 99) && calls == 1 && disk["receipts"]["b"]["status"] == "expired",
        "expired delivery is recorded separately");
  Json other = good;
  other["command"] = "unknown";
  CHECK(deliver("c", other) && calls == 1, "unknown commands are rejected");
  int id = 0;
  for (const auto& value : Json::array({nullptr, true, "37", 37.5, -1, 101})) {
    other = good;
    other["payload"]["level"] = value;
    CHECK(deliver("invalid" + std::to_string(id++), other) && calls == 1, "invalid level is rejected");
  }
  fail_on = writes + 2;
  CHECK(!deliver("interrupted", good) && calls == 2, "success persistence can fail after applying");
  session = disk;
  CHECK(deliver("interrupted", good) && calls == 2 && disk["receipts"]["interrupted"]["status"] == "unknown",
        "durable unknown result prevents re-execution");
}

int main() {
  test_volume_delivery();
  test_hmac_rfc4231();
  test_hmac_rfc4231_2();
  test_sha256_empty();
  test_hinnant_roundtrip();
  test_hinnant_known_point();
  test_resolve_at();
  test_device_code();
  test_cloud_poll_interval();
  test_rpc_http_status();
  test_rpc_base_url();
  test_settings_scroll_bounds();
  if (g_fail == 0) {
    std::printf("\n全部测试通过\n");
    return 0;
  }
  std::printf("\n%d 项测试失败\n", g_fail);
  return 1;
}
