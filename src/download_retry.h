// 升级包下载的续传/重试纯判定。
// 防的症状：Release 资产正常但客户端在 192 KiB 处断流，单次 GET 直接报
// "download incomplete"；或者服务端忽略 Range 返回 200 时把整包追加到半截文件
// 后面，得到体积更大却已经损坏的 EXE。这里不碰 WinHTTP / 句柄 / 文件系统，
// 只做可单测的响应头与重试节奏判定。
#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>

namespace http_client {
namespace download_retry {

struct Config {
  // 总尝试次数（第一次 + 重试次数）。升级包只有 2 MB，4 次足够覆盖偶发断流。
  int max_attempts = 4;
  // 第一次失败后的等待；后续指数退避，上限见 backoff_ms()。
  unsigned int backoff_ms = 250;
};

inline bool has_attempts_left(int attempts_used, const Config& cfg) {
  return attempts_used < cfg.max_attempts;
}

inline unsigned int backoff_ms(int attempts_used, const Config& cfg) {
  if (!has_attempts_left(attempts_used, cfg) || attempts_used <= 0) return 0;
  unsigned int shift = static_cast<unsigned int>(attempts_used - 1);
  if (shift > 4) shift = 4;  // 250/500/1000/2000/4000 ms 封顶
  unsigned int delay = cfg.backoff_ms;
  for (unsigned int i = 0; i < shift; ++i) {
    if (delay > 2000) return 4000;
    delay *= 2;
  }
  return delay > 4000 ? 4000 : delay;
}

inline bool parse_decimal(const std::string& text, std::size_t& pos, uint64_t& value) {
  if (pos >= text.size() || text[pos] < '0' || text[pos] > '9') return false;
  uint64_t parsed = 0;
  while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') {
    const uint64_t digit = static_cast<uint64_t>(text[pos] - '0');
    // windows.h 定义了 max 宏，这里必须把 std::numeric_limits::max 括起来。
    if (parsed > ((std::numeric_limits<uint64_t>::max)() - digit) / 10) return false;
    parsed = parsed * 10 + digit;
    ++pos;
  }
  value = parsed;
  return true;
}

// 只接受 RFC 7233 的 "bytes <start>-<end>/<total>" 形式；"bytes 0-1/*"
// 这类未知总长的响应不能拿来续传，否则最终体积校验没有可信基准。
inline bool parse_content_range(const std::string& text, uint64_t& start, uint64_t& end,
                                uint64_t& total) {
  const std::string prefix = "bytes ";
  if (text.size() < prefix.size() || text.compare(0, prefix.size(), prefix) != 0) return false;
  std::size_t pos = prefix.size();
  uint64_t s = 0;
  uint64_t e = 0;
  uint64_t t = 0;
  if (!parse_decimal(text, pos, s)) return false;
  if (pos >= text.size() || text[pos] != '-') return false;
  ++pos;
  if (!parse_decimal(text, pos, e)) return false;
  if (pos >= text.size() || text[pos] != '/') return false;
  ++pos;
  if (!parse_decimal(text, pos, t)) return false;
  if (pos != text.size()) return false;
  if (t == 0 || s > e || e >= t) return false;
  start = s;
  end = e;
  total = t;
  return true;
}

// 续传必须同时满足：206 响应的起点就是本地已写字节、总长与首次响应一致、
// Content-Range 的结束位置正好落在总长前一字节。任一不符都要重新开始，
// 否则会把不同版本或重复片段拼成一个能通过体积校验的坏 EXE。
inline bool can_resume(const std::string& content_range, uint64_t offset, uint64_t total) {
  uint64_t s = 0;
  uint64_t e = 0;
  uint64_t t = 0;
  if (!parse_content_range(content_range, s, e, t)) return false;
  return total != 0 && t == total && s == offset && e == t - 1;
}

}  // namespace download_retry
}  // namespace http_client
