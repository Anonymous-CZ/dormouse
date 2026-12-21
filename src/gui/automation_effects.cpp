#include "gui/automation_effects.h"

#include <algorithm>
#include <condition_variable>
#include <mutex>
#include "sound_lock.h"
#include "volume.h"

namespace gui::automation_effects {
namespace {
// 所有流水线及旧联动的批处理共享一个 FIFO 执行序列。等待延迟与进程关闭均不占用此队列。
std::mutex g_mutex;
std::condition_variable g_cv;
uint64_t g_next = 0;
uint64_t g_serving = 0;
class EffectTurn {
 public:
  EffectTurn() {
    std::unique_lock<std::mutex> lock(g_mutex);
    const auto ticket = g_next++;
    g_cv.wait(lock, [&] { return g_serving == ticket; });
  }
  ~EffectTurn() {
    {
      std::lock_guard<std::mutex> lock(g_mutex);
      ++g_serving;
    }
    g_cv.notify_all();
  }
  EffectTurn(const EffectTurn&) = delete;
  EffectTurn& operator=(const EffectTurn&) = delete;
};

void capture(Snapshot& snapshot) {
  snapshot.volume_ok = volume::get_master_volume(snapshot.volume, snapshot.muted);
  snapshot.monitors = display::get_brightness();
  snapshot.sound_lock = sound_lock::enabled();
  snapshot.sound_lock_limit = sound_lock::limit_percent();
  snapshot.valid = true;
}

void note_failure(ApplyResult& result, bool ok, const char* error) {
  if (ok) return;
  result.ok = false;
  if (result.error.empty()) result.error = error;
}

automation_pipeline::NodeOutcome restore(Snapshot& snapshot) {
  if (!snapshot.valid) return {true, ""};
  ApplyResult result;
  if (snapshot.volume_ok) {
    note_failure(result, volume::set_master_volume(snapshot.volume), "恢复主音量失败");
    note_failure(result, volume::set_master_mute(snapshot.muted), "恢复静音失败");
  }
  for (const auto& monitor : snapshot.monitors) {
    const int percent = display::brightness_percent(monitor);
    if (percent < 0) continue;
    const auto written = display::set_brightness_for_monitor(percent, monitor.name);
    note_failure(result, display::any_brightness_supported(written), "恢复显示器亮度失败");
  }
  sound_lock::set_limit_percent(snapshot.sound_lock_limit);
  sound_lock::set_enabled(snapshot.sound_lock);
  snapshot = {};
  return {result.ok, result.error};
}
}  // namespace

ApplyResult apply(const ApplyRequest& request) {
  EffectTurn turn;
  ApplyResult result;
  if (request.volume >= 0) {
    note_failure(result, volume::set_master_volume(request.volume), "联动音量设置失败（无可用音频设备）");
  }
  if (request.set_muted) {
    note_failure(result, volume::set_master_mute(request.muted), "联动静音状态设置失败（无可用音频设备）");
  }
  if (request.brightness >= 0) {
    result.monitors = display::set_brightness(request.brightness, -1);
    result.has_monitors = true;
    note_failure(result, display::any_brightness_supported(result.monitors), "联动亮度设置失败（当前显示器不支持）");
  } else if (!request.restore_brightness.empty()) {
    result.has_monitors = true;
    result.monitors_partial = true;
    for (const auto& entry : request.restore_brightness) {
      const auto written = display::set_brightness(entry.second, entry.first);
      result.monitors.insert(result.monitors.end(), written.begin(), written.end());
    }
    note_failure(result, display::any_brightness_supported(result.monitors), "联动亮度恢复失败（当前显示器不支持）");
  }
  result.volume_ok = volume::get_master_volume(result.volume, result.muted);
  return result;
}

bool is_system_node(automation_pipeline::NodeKind kind) {
  using K = automation_pipeline::NodeKind;
  return kind == K::SetVolume || kind == K::SetBrightness || kind == K::SoundLock ||
         kind == K::SoundLockLimit || kind == K::RestoreSnapshot;
}

automation_pipeline::NodeOutcome execute(const automation_pipeline::Node& node, Snapshot& snapshot,
                                         const std::atomic<bool>& abort) {
  using K = automation_pipeline::NodeKind;
  EffectTurn turn;
  if (abort.load()) return {false, "执行已中断"};
  if (node.kind == K::RestoreSnapshot) return restore(snapshot);
  if (!is_system_node(node.kind)) return {false, "未知系统设置节点"};
  if (!snapshot.valid) capture(snapshot);
  if (abort.load()) return {false, "执行已中断"};
  switch (node.kind) {
    case K::SetVolume:
      if (!snapshot.volume_ok) return {false, "无法读取主音量快照"};
      if (!volume::set_master_volume(node.value)) return {false, "设置主音量失败"};
      break;
    case K::SetBrightness: {
      const auto written = display::set_brightness(node.value);
      if (!display::any_brightness_supported(written)) return {false, "设置亮度失败"};
      for (const auto& monitor : snapshot.monitors) {
        if (!display::is_brightness_supported(monitor)) continue;
        const auto found = std::find_if(written.begin(), written.end(), [&](const auto& value) {
          return value.name == monitor.name && display::is_brightness_supported(value);
        });
        if (found == written.end()) return {false, "部分显示器亮度设置失败"};
      }
      break;
    }
    case K::SoundLock: sound_lock::set_enabled(node.value != 0); break;
    case K::SoundLockLimit: sound_lock::set_limit_percent(node.value); break;
    default: return {false, "未知系统设置节点"};
  }
  return {true, ""};
}
}  // namespace gui::automation_effects
