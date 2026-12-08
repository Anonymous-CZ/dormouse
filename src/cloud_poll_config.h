#pragma once

#include <algorithm>
#include <string>

namespace cloud_poll_config {

// 拉取节奏（查远程命令）：默认 15s，最低 10s。
constexpr int kDefaultIntervalSec = 15;
constexpr int kMinIntervalSec = 10;

// 上报节奏（向云端同步本机能力状态）：默认 60s，最低 5s。
// 与拉取节奏分开：查命令可以低频（没人下命令时空转），能力状态同步是网页端
// 「这台设备现在允许什么」的唯一来源，默认放宽到 60s 省流量，用户可调到 5s。
constexpr int kDefaultPushIntervalSec = 60;
constexpr int kMinPushIntervalSec = 5;

bool parse_interval_sec(const std::string& text, int& value);
int normalize_interval_sec(int value);

bool parse_push_interval_sec(const std::string& text, int& value);
int normalize_push_interval_sec(int value);

// 下一轮等待秒数：拉取与上报两个节奏取小（任一到期就该走一轮；两者都到期时
// 立即轮）。两个节奏独立可调，取小保证「上报 5s + 拉取 60s」时上报不会被积压。
inline int next_cycle_sec(int pull_sec, int push_sec) {
  return (std::min)(pull_sec, push_sec);
}

}  // namespace cloud_poll_config