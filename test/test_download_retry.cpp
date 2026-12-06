// 单元测试：升级包下载的 Range 响应判定与重试退避（src/download_retry.h）。
// 防的症状：v3.28.0 下载 v3.31.1 时只收到 196608/2041856 字节就直接失败；
// 修法里最容易写错的两处是「把服务端忽略 Range 的 200 全量响应续写到半截文件」
// 和「重试退避写成 0 导致 tight loop」，这里用纯判定钉死。
#include <cstdint>
#include <cstdio>
#include <string>

#include "download_retry.h"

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

void test_parse_content_range() {
  using http_client::download_retry::parse_content_range;
  uint64_t start = 0;
  uint64_t end = 0;
  uint64_t total = 0;
  CHECK(parse_content_range("bytes 196608-2041855/2041856", start, end, total) &&
            start == 196608 && end == 2041855 && total == 2041856,
        "parse real GitHub 206 Content-Range");
  CHECK(!parse_content_range("bytes 0-1/*", start, end, total),
        "reject unknown total");
  CHECK(!parse_content_range("bytes 10-5/20", start, end, total),
        "reject reversed range");
  CHECK(!parse_content_range("bytes 0-0/0", start, end, total),
        "reject zero total");
  CHECK(!parse_content_range("bytes 0-1/2 trailing", start, end, total),
        "reject trailing junk");
  CHECK(!parse_content_range("bytes 18446744073709551616-1/2", start, end, total),
        "reject overflow instead of wrapping offset");
}

void test_can_resume() {
  using http_client::download_retry::can_resume;
  CHECK(can_resume("bytes 196608-2041855/2041856", 196608, 2041856),
        "resume exact offset and total");
  CHECK(!can_resume("bytes 0-2041855/2041856", 196608, 2041856),
        "server ignored Range (200 full body) must restart");
  CHECK(!can_resume("bytes 196608-2041855/1999999", 196608, 2041856),
        "asset changed mid-download must restart");
  CHECK(!can_resume("bytes 196608-2041854/2041856", 196608, 2041856),
        "end not at total-1 must restart");
  CHECK(!can_resume("bytes 196608-2041855/2041856", 196608, 0),
        "unknown expected total must restart");
}

void test_retry_budget() {
  using http_client::download_retry::Config;
  using http_client::download_retry::backoff_ms;
  using http_client::download_retry::has_attempts_left;
  const Config cfg;
  CHECK(cfg.max_attempts == 4, "default four attempts total");
  CHECK(has_attempts_left(0, cfg) && has_attempts_left(3, cfg) &&
            !has_attempts_left(4, cfg) && !has_attempts_left(5, cfg),
        "retry budget stops after max attempts");
  CHECK(backoff_ms(0, cfg) == 0 && backoff_ms(4, cfg) == 0,
        "no delay before first attempt or after budget exhausted");
  CHECK(backoff_ms(1, cfg) == 250 && backoff_ms(2, cfg) == 500 &&
            backoff_ms(3, cfg) == 1000,
        "exponential backoff stays bounded and non-zero");
}

}  // namespace

int main() {
  test_parse_content_range();
  test_can_resume();
  test_retry_budget();
  return g_fail != 0;
}
