#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "nlohmann/json.hpp"
#include "wake_repeat.h"

namespace program_store {

// 触发方式。3.14.0 新增 Weekdays（工作日，周一~周五）：它过去只能靠「Weekly + 掩码 127→
// 0x3E 的手工换算」表达，而计划中心要让用户直接二选一，所以补成一等公民。
// 取值顺序把 Weekdays 放在末尾：序列化按**名字**（once/daily/weekly/weekdays）走，
// 但顺序仍按「不动既有值」处理，免得任何按整数比较的历史代码（含调试器里的观察）出错。
enum class Trigger { Once, Daily, Weekly, Weekdays };
enum class ProgramOperation { Start, Stop };

// 由触发方式还原成与电源计划共用的重复语义（wake_repeat::Spec）。两条链路共用一套
// 「下一次到点 / 还有没有下一条」的判定，避免各自维护一份看起来一样的循环。
inline wake_repeat::Spec repeat_spec(Trigger trigger, const std::string& local_time,
                                     uint8_t weekdays, int remaining) {
  wake_repeat::Spec spec;
  switch (trigger) {
    case Trigger::Daily: spec.mode = wake_repeat::Repeat::Daily; break;
    case Trigger::Weekly: spec.mode = wake_repeat::Repeat::Weekly; break;
    case Trigger::Weekdays: spec.mode = wake_repeat::Repeat::Weekdays; break;
    default: spec.mode = wake_repeat::Repeat::Once; break;
  }
  int minute = 0;
  if (wake_repeat::parse_hhmm(local_time, minute)) spec.minute_of_day = minute;
  spec.weekdays = weekdays;
  spec.remaining = remaining;
  return spec;
}

struct ProgramProfile {
  std::string id;
  std::string name;
  bool enabled = true;
  std::wstring executable_path;
  std::wstring arguments;
  std::wstring working_directory;
  bool elevate = false;
  std::string process_name;
  std::wstring window_title;
  bool force_terminate_after_close = false;
  int graceful_close_timeout_sec = 30;
  bool close_before_hibernate = false;
  bool close_before_sleep = false;
  // 游戏联动第一版：检测到进程后应用并在退出后恢复系统设置。
  bool automation_enabled = false;
  std::string automation_flow_name = "流程 1";
  std::string automation_trigger = "process_start";  // process_start / leigod_success
  bool automation_apply_volume = true;
  bool automation_apply_brightness = true;
  bool automation_apply_sound_lock = true;
  bool automation_start_target = true;
  bool automation_stop_leigod = false;
  int automation_volume = 80;
  int automation_brightness = 70;
  bool automation_sound_lock = true;
  int automation_grace_sec = 120;
  int64_t config_revision = 0;
};

struct ManagedLaunch {
  std::string program_id;
  uint32_t root_pid = 0;
  int64_t started_at_ms = 0;
  std::string last_result;
};

struct ProgramSchedule {
  std::string id;
  std::string program_id;
  ProgramOperation operation = ProgramOperation::Start;
  Trigger trigger = Trigger::Once;
  int64_t once_at_ms = 0;
  std::string local_time;
  uint8_t weekdays = 0;
  bool enabled = true;
  int64_t next_run_at_ms = 0;
  int64_t last_run_at_ms = 0;
  std::string last_result;
  std::string label;
  // 3.14.0：创建时间。计划中心的列表有「创建时间」列，两类来源必须都能给出来；
  // 旧配置里没有这个字段，读出来是 0（界面显示空，不猜一个假时间）。
  int64_t created_at_ms = 0;
  // 3.14.0：剩余触发次数。0 = 不限；n>0 = 还会触发 n 次（含已排定未触发的这一次）。
  // 触发时递减，用尽即把 enabled 置 false（与 Trigger::Once 同一条收尾路径）。
  int repeat_remaining = 0;

  // 本条的重复日程（Spec 视图）：next_run_at_ms 与列表描述都只认它。
  wake_repeat::Spec spec() const {
    return repeat_spec(trigger, local_time, weekdays, repeat_remaining);
  }
};

struct Store {
  std::vector<ProgramProfile> profiles;
  std::vector<ProgramSchedule> schedules;
  std::vector<ManagedLaunch> launches;
};

struct ValidationResult {
  bool ok = false;
  std::string message;
};

ValidationResult validate_profile(const ProgramProfile& profile);
nlohmann::json to_json(const Store& store);
Store from_json(const nlohmann::json& value);
bool remote_command_payload_valid(const std::string& command, const nlohmann::json& payload);
int64_t next_run_at_ms(const ProgramSchedule& schedule, int64_t now_epoch_ms,
                       int64_t local_offset_ms);
Store read_settings(const nlohmann::json& settings);
void write_settings(nlohmann::json& settings, const Store& store);

}  // namespace program_store
