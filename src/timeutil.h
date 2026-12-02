// 时间工具：Hinnant 公历算法 + 本地墙钟解析/格式化。
// 纯 C++17 实现，不引入 chrono/ICU，与 Rust 版 timeutil.rs 逐位对齐（可移植其单测）。
#pragma once

#include <cstdint>
#include <string>

namespace timeutil {

// 本地墙钟（24h 制）。
struct Wall {
  int64_t y = 1970;
  int64_t mo = 1;
  int64_t d = 1;
  int64_t h = 0;
  int64_t mi = 0;
  int64_t s = 0;
};

// epoch 毫秒 + 时区偏移（本地 = UTC + offset）→ 本地墙钟。
Wall epoch_ms_to_wall(int64_t epoch_ms, int64_t offset_ms);

// 本地墙钟 → epoch 毫秒（需减回时区偏移）。
int64_t wall_to_epoch_ms(const Wall& w, int64_t offset_ms);

// 格式化为 "YYYY-MM-DD HH:MM:SS"（本地时间）。
std::string fmt_local(int64_t epoch_ms, int64_t offset_ms);

// 解析定点表达式并求值为 epoch 毫秒（本地时间）。支持：
//   "HH:MM" / "HH:MM:SS"           → 今天该时刻；已过则明天
//   "YYYY-MM-DD"                   → 当天 00:00:00
//   "YYYY-MM-DD HH:MM[:SS]"        → 精确时刻
// 非法输入抛 std::runtime_error（消息与 Rust 版逐字对齐）。
int64_t resolve_at(const std::string& expr, int64_t now_epoch_ms, int64_t offset_ms);

}  // namespace timeutil
