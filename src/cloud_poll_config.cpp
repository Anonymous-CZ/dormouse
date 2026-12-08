#include "cloud_poll_config.h"

#include <charconv>

namespace cloud_poll_config {

bool parse_interval_sec(const std::string& text, int& value) {
  if (text.empty()) return false;

  int parsed = 0;
  const char* begin = text.data();
  const char* end = begin + text.size();
  auto result = std::from_chars(begin, end, parsed);
  if (result.ec != std::errc() || result.ptr != end || parsed < kMinIntervalSec) {
    return false;
  }

  value = parsed;
  return true;
}

int normalize_interval_sec(int value) {
  return value >= kMinIntervalSec ? value : kDefaultIntervalSec;
}

bool parse_push_interval_sec(const std::string& text, int& value) {
  if (text.empty()) return false;

  int parsed = 0;
  const char* begin = text.data();
  const char* end = begin + text.size();
  auto result = std::from_chars(begin, end, parsed);
  if (result.ec != std::errc() || result.ptr != end || parsed < kMinPushIntervalSec) {
    return false;
  }

  value = parsed;
  return true;
}

int normalize_push_interval_sec(int value) {
  return value >= kMinPushIntervalSec ? value : kDefaultPushIntervalSec;
}

}  // namespace cloud_poll_config