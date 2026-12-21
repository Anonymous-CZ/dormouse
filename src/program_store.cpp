#include "program_store.h"

#include <filesystem>
#include <stdexcept>

#include <set>

namespace program_store {
namespace {

constexpr size_t kMaxNameLength = 120;
constexpr size_t kMaxArgumentLength = 1024;
constexpr size_t kMaxTitleLength = 256;

const char* trigger_name(Trigger trigger) {
  switch (trigger) {
    case Trigger::Once: return "once";
    case Trigger::Daily: return "daily";
    case Trigger::Weekly: return "weekly";
    case Trigger::Weekdays: return "weekdays";
  }
  return "once";
}

Trigger parse_trigger(const std::string& value) {
  if (value == "daily") return Trigger::Daily;
  if (value == "weekly") return Trigger::Weekly;
  if (value == "weekdays") return Trigger::Weekdays;
  return Trigger::Once;
}

const char* operation_name(ProgramOperation operation) {
  return operation == ProgramOperation::Stop ? "stop" : "start";
}

ProgramOperation parse_operation(const std::string& value) {
  return value == "stop" ? ProgramOperation::Stop : ProgramOperation::Start;
}

nlohmann::json profile_json(const ProgramProfile& profile) {
  return {{"id", profile.id}, {"name", profile.name}, {"enabled", profile.enabled},
          {"executablePath", std::filesystem::path(profile.executable_path).u8string()},
          {"arguments", std::filesystem::path(profile.arguments).u8string()},
          {"workingDirectory", std::filesystem::path(profile.working_directory).u8string()},
          {"elevate", profile.elevate}, {"processName", profile.process_name},
          {"windowTitle", std::filesystem::path(profile.window_title).u8string()},
          {"forceTerminateAfterClose", profile.force_terminate_after_close},
          {"gracefulCloseTimeoutSec", profile.graceful_close_timeout_sec},
          {"closeBeforeHibernate", profile.close_before_hibernate},
          {"closeBeforeSleep", profile.close_before_sleep},
           {"automationEnabled", profile.automation_enabled},
           {"automationFlowName", profile.automation_flow_name},
           {"automationTrigger", profile.automation_trigger},
           {"automationApplyVolume", profile.automation_apply_volume},
           {"automationApplyBrightness", profile.automation_apply_brightness},
           {"automationApplySoundLock", profile.automation_apply_sound_lock},
           {"automationStartTarget", profile.automation_start_target},
           {"automationStopLeigod", profile.automation_stop_leigod},
          {"automationVolume", profile.automation_volume},
          {"automationBrightness", profile.automation_brightness},
          {"automationSoundLock", profile.automation_sound_lock},
          {"automationGraceSec", profile.automation_grace_sec},
          {"configRevision", profile.config_revision}};
}

bool has_only_keys(const nlohmann::json& payload, const std::set<std::string>& allowed) {
  if (!payload.is_object()) return false;
  for (auto it = payload.begin(); it != payload.end(); ++it) {
    if (allowed.find(it.key()) == allowed.end()) return false;
  }
  return true;
}

bool parse_local_time(const std::string& value, int64_t& hour, int64_t& minute) {
  if (value.size() != 5 || value[2] != ':') return false;
  if (value[0] < '0' || value[0] > '9' || value[1] < '0' || value[1] > '9' ||
      value[3] < '0' || value[3] > '9' || value[4] < '0' || value[4] > '9') return false;
  hour = (value[0] - '0') * 10 + (value[1] - '0');
  minute = (value[3] - '0') * 10 + (value[4] - '0');
  return hour < 24 && minute < 60;
}

// 取一个「非负整数」字段并校验范围。刻意不用 payload.value(key, uint8_t{})：
// 越界/负数在 nlohmann 的 get<uint8_t>() 上可能抛 type_error，而本函数在**校验路径**里，
// 抛异常等于让一条畸形远程报文把指令处理线程打挂（本该回 invalid_payload）。
//
// 两种整数存储都要认：nlohmann 把「字面量写进来的小整数」存成 number_integer，
// 只有超 int64 或显式 unsigned 才存 number_unsigned —— 只认后者会把正常报文全判非法。
bool unsigned_in_range(const nlohmann::json& payload, const char* key, uint64_t low,
                       uint64_t high) {
  const auto it = payload.find(key);
  if (it == payload.end() || !it->is_number_integer()) return false;
  if (it->is_number_unsigned()) {
    const uint64_t value = it->get<uint64_t>();
    return value >= low && value <= high;
  }
  const int64_t value = it->get<int64_t>();
  if (value < 0) return false;
  const auto positive = static_cast<uint64_t>(value);
  return positive >= low && positive <= high;
}

}  // namespace

ValidationResult validate_profile(const ProgramProfile& profile) {
  if (profile.id.empty() || profile.name.empty() || profile.name.size() > kMaxNameLength) {
    return {false, "profile id and name are required"};
  }
  if (profile.executable_path.empty() || !std::filesystem::path(profile.executable_path).is_absolute()) {
    return {false, "executable path must be absolute"};
  }
  std::error_code error;
  if (!std::filesystem::is_regular_file(profile.executable_path, error) ||
      std::filesystem::path(profile.executable_path).extension() != L".exe") {
    return {false, "executable path must point to an existing exe"};
  }
  if (!profile.working_directory.empty() &&
      !std::filesystem::is_directory(profile.working_directory, error)) {
    return {false, "working directory must exist"};
  }
  if (profile.arguments.size() > kMaxArgumentLength || profile.window_title.size() > kMaxTitleLength) {
    return {false, "profile text is too long"};
  }
  if (profile.graceful_close_timeout_sec < 1 || profile.graceful_close_timeout_sec > 30) {
    return {false, "graceful close timeout must be between 1 and 30 seconds"};
  }
  if (profile.automation_volume < 0 || profile.automation_volume > 100 ||
      profile.automation_brightness < 0 || profile.automation_brightness > 100 ||
      profile.automation_grace_sec < 1 || profile.automation_grace_sec > 3600) {
    return {false, "automation values are out of range"};
  }
  return {true, ""};
}

nlohmann::json to_json(const Store& store) {
  nlohmann::json result{{"version", 2}, {"profiles", nlohmann::json::array()},
                        {"schedules", nlohmann::json::array()}, {"launches", nlohmann::json::array()}};
  for (const auto& profile : store.profiles) result["profiles"].push_back(profile_json(profile));
  for (const auto& schedule : store.schedules) {
    result["schedules"].push_back({{"id", schedule.id}, {"programId", schedule.program_id},
      {"operation", operation_name(schedule.operation)}, {"trigger", trigger_name(schedule.trigger)},
      {"onceAtMs", schedule.once_at_ms}, {"localTime", schedule.local_time}, {"weekdays", schedule.weekdays},
      {"enabled", schedule.enabled}, {"nextRunAtMs", schedule.next_run_at_ms},
      {"lastRunAtMs", schedule.last_run_at_ms}, {"lastResult", schedule.last_result},
      // 3.14.0：剩余触发次数（0 = 不限）与创建时间。旧版本读这份配置时忽略它们，双向兼容。
      {"repeatRemaining", schedule.repeat_remaining},
      {"createdAtMs", schedule.created_at_ms},
      {"label", schedule.label}});
  }
  for (const auto& launch : store.launches) {
    result["launches"].push_back({{"programId", launch.program_id}, {"rootPid", launch.root_pid},
      {"startedAtMs", launch.started_at_ms}, {"lastResult", launch.last_result}});
  }
  return result;
}

Store from_json(const nlohmann::json& value) {
  Store store;
  if (!value.is_object()) return store;
  if (const auto profiles = value.find("profiles"); profiles != value.end() && profiles->is_array()) {
    for (const auto& item : *profiles) {
      if (!item.is_object()) continue;
      ProgramProfile profile;
      profile.id = item.value("id", "");
      profile.name = item.value("name", "");
      profile.enabled = item.value("enabled", true);
      profile.executable_path = std::filesystem::u8path(item.value("executablePath", "")).wstring();
      profile.arguments = std::filesystem::u8path(item.value("arguments", "")).wstring();
      profile.working_directory = std::filesystem::u8path(item.value("workingDirectory", "")).wstring();
      profile.elevate = item.value("elevate", false);
      profile.process_name = item.value("processName", "");
      profile.window_title = std::filesystem::u8path(item.value("windowTitle", "")).wstring();
      profile.force_terminate_after_close = item.value("forceTerminateAfterClose", false);
      profile.graceful_close_timeout_sec = item.value("gracefulCloseTimeoutSec", 30);
      profile.close_before_hibernate = item.value("closeBeforeHibernate", false);
      profile.close_before_sleep = item.value("closeBeforeSleep", false);
       profile.automation_enabled = item.value("automationEnabled", false);
       profile.automation_flow_name = item.value("automationFlowName", "流程 1");
       profile.automation_trigger = item.value("automationTrigger", "process_start");
       profile.automation_apply_volume = item.value("automationApplyVolume", true);
       profile.automation_apply_brightness = item.value("automationApplyBrightness", true);
       profile.automation_apply_sound_lock = item.value("automationApplySoundLock", true);
       profile.automation_start_target = item.value("automationStartTarget", true);
       profile.automation_stop_leigod = item.value("automationStopLeigod", false);
      profile.automation_volume = item.value("automationVolume", 80);
      profile.automation_brightness = item.value("automationBrightness", 70);
      profile.automation_sound_lock = item.value("automationSoundLock", true);
      profile.automation_grace_sec = item.value("automationGraceSec", 120);
      if (profile.automation_volume < 0 || profile.automation_volume > 100) profile.automation_volume = 80;
      if (profile.automation_brightness < 0 || profile.automation_brightness > 100) profile.automation_brightness = 70;
      if (profile.automation_grace_sec < 1 || profile.automation_grace_sec > 3600) profile.automation_grace_sec = 120;
      profile.config_revision = item.value("configRevision", int64_t{0});
      if (validate_profile(profile).ok) store.profiles.push_back(std::move(profile));
    }
  }
  if (const auto schedules = value.find("schedules"); schedules != value.end() && schedules->is_array()) {
    for (const auto& item : *schedules) {
      if (!item.is_object()) continue;
      ProgramSchedule schedule;
      schedule.id = item.value("id", "");
      schedule.program_id = item.value("programId", "");
      schedule.operation = parse_operation(item.value("operation", "start"));
      schedule.trigger = parse_trigger(item.value("trigger", "once"));
      schedule.once_at_ms = item.value("onceAtMs", int64_t{0});
      schedule.local_time = item.value("localTime", "");
      schedule.weekdays = item.value("weekdays", uint8_t{0});
      schedule.enabled = item.value("enabled", true);
      schedule.next_run_at_ms = item.value("nextRunAtMs", int64_t{0});
      schedule.last_run_at_ms = item.value("lastRunAtMs", int64_t{0});
      schedule.last_result = item.value("lastResult", "");
      schedule.created_at_ms = item.value("createdAtMs", int64_t{0});
      // 3.14.0：缺失（旧配置）/ 类型不符 / 负数一律按「不限」处理，绝不抛异常。
      const int64_t remaining = item.value("repeatRemaining", int64_t{0});
      schedule.repeat_remaining = remaining > 0 ? static_cast<int>(remaining) : 0;
      schedule.label = item.value("label", "");
      if (!schedule.id.empty() && !schedule.program_id.empty()) store.schedules.push_back(std::move(schedule));
    }
  }
  return store;
}

bool remote_command_payload_valid(const std::string& command, const nlohmann::json& payload) {
  if (command == "program_start" || command == "program_stop") {
    return has_only_keys(payload, {"program_id"}) && payload.value("program_id", "").size() > 0;
  }
  if (command == "program_schedule_delete") {
    return has_only_keys(payload, {"schedule_id"}) && payload.value("schedule_id", "").size() > 0;
  }
  if (command == "program_config_delete") {
    return has_only_keys(payload, {"program_id", "config_revision"}) &&
           payload.value("program_id", "").size() > 0 &&
           payload.contains("config_revision") && payload["config_revision"].is_number_integer() &&
           payload["config_revision"].get<int64_t>() >= 0;
  }
  if (command == "program_config_upsert") {
    static const std::set<std::string> allowed = {
        "program_id", "name", "enabled", "executable_path", "arguments",
        "working_directory", "elevate", "process_name", "window_title",
        "force_terminate_after_close", "graceful_close_timeout_sec",
        "close_before_hibernate", "close_before_sleep", "config_revision"};
    if (!has_only_keys(payload, allowed) || payload.value("program_id", "").empty() ||
        !payload.contains("name") || !payload["name"].is_string() ||
        !payload.contains("executable_path") || !payload["executable_path"].is_string() ||
        !payload.contains("config_revision") || !payload["config_revision"].is_number_integer()) {
      return false;
    }
    return payload["config_revision"].get<int64_t>() >= 0;
  }
  if (command == "program_schedule_upsert") {
    if (!has_only_keys(payload, {"schedule_id", "program_id", "operation", "trigger", "once_at_ms",
                                 "local_time", "weekdays", "enabled", "repeat_count", "label"}) ||
        payload.value("program_id", "").empty()) {
      return false;
    }
    const auto operation = payload.value("operation", "start");
    const auto trigger = payload.value("trigger", "once");
    // 3.14.0：新增 weekdays（工作日，周一~周五）与 repeat_count（剩余次数，0 = 不限）。
    // 旧网页不带这两个字段时行为与 3.13.0 逐字一致。
    if ((operation != "start" && operation != "stop") ||
        (trigger != "once" && trigger != "daily" && trigger != "weekly" &&
         trigger != "weekdays")) {
      return false;
    }
    if (payload.contains("repeat_count") && !unsigned_in_range(payload, "repeat_count", 0, 100000)) {
      return false;
    }
    if (trigger == "once") {
      return payload.contains("once_at_ms") && payload["once_at_ms"].is_number_integer() &&
             payload["once_at_ms"].get<int64_t>() > 0;
    }
    int64_t hour = 0;
    int64_t minute = 0;
    if (!payload.contains("local_time") || !payload["local_time"].is_string() ||
        !parse_local_time(payload["local_time"].get<std::string>(), hour, minute)) {
      return false;
    }
    // 只有「每周指定星期」需要用户给掩码；工作日由客户端按固定掩码展开，不收网页的值。
    return trigger != "weekly" || unsigned_in_range(payload, "weekdays", 1, 127);
  }
  return false;
}

int64_t next_run_at_ms(const ProgramSchedule& schedule, int64_t now_epoch_ms,
                       int64_t local_offset_ms) {
  // 一次性是绝对时刻（HH:MM 由调用方经 timeutil::resolve_at 解析成 once_at_ms），
  // 与重复日程无关。
  if (schedule.trigger == Trigger::Once) return schedule.once_at_ms;
  // 时刻必须先自证合法：不校验的话下面的 Spec 会把解析失败的 "25:00" 当成「00:00」，
  // 于是调用方（远程 / 计划中心）拿到一个看似正常的到点时刻，实际排在了半夜。
  int64_t hour = 0;
  int64_t minute = 0;
  if (!parse_local_time(schedule.local_time, hour, minute)) return 0;
  // 3.14.0：其余模式统一交给 wake_repeat::next_due —— 与电源计划共用同一套「逐日推进、
  // 按本地墙钟判星期、严格晚于 now」。此前这里自己算 weekday_sunday_zero +
  // 「candidate + 天数 × 86400000」，夏令时切换那天（只有 23 / 25 小时）会把整条日程
  // 推移一小时；电源计划那条链路早就换成逐日重算了，两条链路不该有两种历法。
  const auto due = wake_repeat::next_due(schedule.spec(), now_epoch_ms, local_offset_ms);
  return due.value_or(0);
}

Store read_settings(const nlohmann::json& settings) {
  if (!settings.is_object()) return {};
  const auto it = settings.find("programControl");
  return it == settings.end() ? Store{} : from_json(*it);
}

void write_settings(nlohmann::json& settings, const Store& store) {
  if (!settings.is_object()) settings = nlohmann::json::object();
  // 软件配置、计划和流水线共用 programControl，但分别由各自的宿主维护。
  // 保存一次软件启停结果时也必须保留流水线及未来版本的附加字段。
  auto& control = settings["programControl"];
  if (!control.is_object()) control = nlohmann::json::object();
  const auto data = to_json(store);
  control.update(data);
}

}  // namespace program_store
