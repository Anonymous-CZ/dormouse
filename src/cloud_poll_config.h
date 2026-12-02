#pragma once

#include <string>

namespace cloud_poll_config {

constexpr int kDefaultIntervalSec = 15;
constexpr int kMinIntervalSec = 10;

bool parse_interval_sec(const std::string& text, int& value);
int normalize_interval_sec(int value);

}  // namespace cloud_poll_config