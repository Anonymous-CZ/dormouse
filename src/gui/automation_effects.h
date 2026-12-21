#pragma once

#include <atomic>
#include <utility>
#include "automation_pipeline_math.h"
#include "display.h"

namespace gui::automation_effects {

// 旧联动的批处理载荷和结果。保留 display_host 的回读及部分屏语义。
struct ApplyRequest {
  int volume = -1;
  bool set_muted = false;
  bool muted = false;
  int brightness = -1;
  std::vector<std::pair<int, int>> restore_brightness;
};
struct ApplyResult {
  bool ok = true;
  std::string error;
  bool volume_ok = false;
  int volume = 0;
  bool muted = false;
  bool has_monitors = false;
  bool monitors_partial = false;
  std::vector<display::MonitorBrightness> monitors;
};
ApplyResult apply(const ApplyRequest& request);

// 每次流水线执行持有自己的快照，仅在首次系统设置节点到达时读取。
struct Snapshot {
  bool valid = false;
  bool volume_ok = false;
  int volume = 0;
  bool muted = false;
  std::vector<display::MonitorBrightness> monitors;
  bool sound_lock = false;
  int sound_lock_limit = 0;
};

bool is_system_node(automation_pipeline::NodeKind kind);
// 系统节点按到达顺序串行执行，首次采集和对应写入属于同一个临界区。
automation_pipeline::NodeOutcome execute(const automation_pipeline::Node& node, Snapshot& snapshot,
                                         const std::atomic<bool>& abort);
}  // namespace gui::automation_effects
