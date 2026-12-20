// 防止游戏短暂退出、重启时重复恢复设置，或恢复前没有保存快照。
#include "program_automation_math.h"

#include <iostream>

namespace {
int failures = 0;
void check(bool value, const char* name) {
  if (!value) { ++failures; std::cerr << "FAIL: " << name << '\n'; }
}
}

int main() {
  using namespace program_automation;
  State state;
  Snapshot current;
  current.volume = 42;
  current.muted = true;
  current.brightness.push_back({0, 61});
  current.brightness.push_back({1, 83});
  check(tick(state, false, 0, 120000, current) == Event::None, "idle stays idle");
  check(tick(state, true, 1000, 120000, current) == Event::Enter, "enter on process edge");
  check(state.snapshot.valid && state.snapshot.volume == 42 &&
            state.snapshot.muted &&
            state.snapshot.brightness.size() == 2 && state.snapshot.brightness[0].percent == 61 &&
            state.snapshot.brightness[1].percent == 83,
        "snapshot captured once");
  check(tick(state, false, 2000, 120000, current) == Event::None, "start grace");
  check(tick(state, true, 5000, 120000, current) == Event::None, "relaunch cancels grace");
  check(state.phase == Phase::Active, "relaunch active");
  check(tick(state, false, 6000, 120000, current) == Event::None, "second grace");
  check(tick(state, false, 125999, 120000, current) == Event::None, "grace not expired");
  check(tick(state, false, 126000, 120000, current) == Event::Restore, "restore after grace");
  check(state.phase == Phase::Idle && state.snapshot.valid, "snapshot remains for restore");
  return failures == 0 ? 0 : 1;
}
