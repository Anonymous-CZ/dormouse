// 软件联动的纯逻辑层：进程边沿、退出宽限期与快照恢复判定。
// 不包含 Windows API，宿主负责把进程和系统设置读写结果转换成这里的输入。
#pragma once

#include <cstdint>
#include <vector>

namespace program_automation {

enum class Phase { Idle, Active, Grace };
enum class Event { None, Enter, Restore };

struct Snapshot {
  bool valid = false;
  int volume = 0;
  bool muted = false;
  struct MonitorBrightness {
    int index = -1;
    int percent = -1;
  };
  std::vector<MonitorBrightness> brightness;
  bool sound_lock = false;
};

struct State {
  Phase phase = Phase::Idle;
  Snapshot snapshot;
  int64_t grace_deadline_ms = 0;
};

// 目标进程出现时进入联动。快照只在 Idle -> Active 的边沿采集一次。
inline Event tick(State& state, bool process_alive, int64_t now_ms, int64_t grace_ms,
                  const Snapshot& current) {
  if (state.phase == Phase::Idle) {
    if (!process_alive) return Event::None;
    state.snapshot = current;
    state.snapshot.valid = true;
    state.phase = Phase::Active;
    state.grace_deadline_ms = 0;
    return Event::Enter;
  }
  if (state.phase == Phase::Active) {
    if (process_alive) return Event::None;
    state.phase = Phase::Grace;
    state.grace_deadline_ms = now_ms + (grace_ms < 0 ? 0 : grace_ms);
    return Event::None;
  }
  if (process_alive) {
    state.phase = Phase::Active;
    state.grace_deadline_ms = 0;
    return Event::None;
  }
  if (now_ms < state.grace_deadline_ms) return Event::None;
  state.phase = Phase::Idle;
  state.grace_deadline_ms = 0;
  const bool had_snapshot = state.snapshot.valid;
  return had_snapshot ? Event::Restore : Event::None;
}

}  // namespace program_automation
