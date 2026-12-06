// 远控命令解析与回执分发（纯逻辑，不 include <windows.h>，可独立链接回归）。
//
// 为什么单独成头：命令文本 → 结构化动作 → 回执状态这条链路上，错误在离屏截图和
// 无硬件机器上根本看不出来（音量越界被当成成功、未知命令回执成 succeeded），只能靠
// 断言兜住。执行侧（volume:: / display:: 等）依赖 windows，全部留在 cloud_link.cpp。
#pragma once

#include <cstdint>
#include <functional>
#include <string>

#include "nlohmann/json.hpp"

namespace gui::remote {

using Json = nlohmann::json;

enum class Action {
  VolumeSet, VolumeStep, VolumeMute,
  MonitorOff, MonitorOn, SetBrightness, GetBrightness, DiagnosePower,
  Hibernate, Sleep, Wake, ScheduleCreate, ScheduleCancel, StatusRefresh,
  SetWakeKeepAwake,
  ProgramStart, ProgramStop, ProgramScheduleUpsert, ProgramScheduleDelete,
  ProgramConfigUpsert, ProgramConfigDelete,
  SetThermalGuard, KillProcess, SetInputLock,
  Unknown,
};

struct Parsed {
  bool ok = false;          // 负载合法、可执行
  Action action = Action::Unknown;
  int level = 0;            // volume_set / set_brightness
  int delta = 0;            // volume_step
  bool mute_set = false;    // volume_mute 带 mute 字段
  bool mute = false;        // volume_mute 的目标状态
  int monitor_index = -1;   // set_brightness 的 monitorIndex（缺省 -1 = 全部屏）
  int minutes = 0;          // set_wake_keep_awake
  std::string id;           // schedule_cancel 的 id
  // wake / schedule_create：at（本地墙钟表达式）、countdownSec（秒）、action、label。
  std::string at;
  int countdown_sec = 0;
  std::string action_str;   // schedule_create 的动作（hibernate / sleep / wake）
  std::string label;
  std::string program_id;   // program_start / stop / schedule_upsert / config_*
  std::string schedule_id;  // program_schedule_delete
  std::string trigger;     // program_schedule_upsert（once / daily / weekly）
  int config_revision = 0; // program_config_*
  // set_thermal_guard：enabled 必需；cpu_max_c / gpu_max_c / fan_max_rpm / notify_sec 可选。
  bool guard_enabled = false;
  int cpu_max_c = 0, gpu_max_c = 0, fan_max_rpm = 0, notify_sec = 0;
  std::string guard_action;  // hibernate / sleep（可选）
  // kill_process：pid + expected_name 必需（禁止 PID 0 / 4 由执行侧判定）。
  uint32_t pid = 0;
  std::string expected_name;
  // set_input_lock：mouse / keyboard 至少一个为真的请求才启用；两者都假 = 解除。
  bool lock_mouse = false, lock_keyboard = false;
  int lock_minutes = 0;    // 可选 1–120；缺省用本机默认（15 分钟）
  std::string error;        // 非法时的简短原因（进回执结果）
};

// 解析一条已拉取的命令。纯函数：只校验形状与取值，不碰系统。
inline Parsed parse(const Json& command) {
  Parsed out;
  if (!command.is_object() || !command.contains("command") || !command.contains("payload")) {
    out.error = "malformed";
    return out;
  }
  const auto& name = command.at("command");
  const auto& payload = command.at("payload");
  if (!name.is_string() || !payload.is_object()) {
    out.error = "malformed";
    return out;
  }
  const std::string cmd = name.get<std::string>();
  if (cmd == "volume_set") {
    if (payload.size() != 1 || !payload.contains("level")) { out.error = "payload"; return out; }
    const auto& level = payload.at("level");
    if (!level.is_number_integer() || level < 0 || level > 100) { out.error = "level"; return out; }
    out.ok = true; out.action = Action::VolumeSet; out.level = level.get<int>();
  } else if (cmd == "volume_step") {
    if (payload.size() != 1 || !payload.contains("delta")) { out.error = "payload"; return out; }
    const auto& delta = payload.at("delta");
    if (!delta.is_number_integer() || delta < -100 || delta > 100) { out.error = "delta"; return out; }
    out.ok = true; out.action = Action::VolumeStep; out.delta = delta.get<int>();
  } else if (cmd == "volume_mute") {
    if (payload.size() > 1 || (!payload.contains("mute") && payload.size() != 0)) { out.error = "payload"; return out; }
    out.ok = true; out.action = Action::VolumeMute;
    if (payload.contains("mute")) {
      const auto& mute = payload.at("mute");
      if (!mute.is_boolean()) { out.ok = false; out.error = "mute"; return out; }
      out.mute_set = true; out.mute = mute.get<bool>();
    }
  } else if (cmd == "monitor_off" || cmd == "monitor_on" || cmd == "get_brightness" ||
             cmd == "diagnose_power") {
    if (payload.size() != 0) { out.error = "payload"; return out; }
    out.ok = true;
    out.action = cmd == "monitor_off" ? Action::MonitorOff
               : cmd == "monitor_on" ? Action::MonitorOn
               : cmd == "get_brightness" ? Action::GetBrightness
               : Action::DiagnosePower;
  } else if (cmd == "set_brightness") {
    // 只允许 level 与 monitorIndex 两个键，其余一律拒绝（空对象命令不允许额外字段）。
    if (!payload.contains("level")) { out.error = "payload"; return out; }
    for (auto it = payload.begin(); it != payload.end(); ++it) {
      const std::string key = it.key();
      if (key != "level" && key != "monitorIndex") { out.error = "payload"; return out; }
    }
    const auto& level = payload.at("level");
    if (!level.is_number_integer() || level < 0 || level > 100) { out.error = "level"; return out; }
    if (payload.contains("monitorIndex")) {
      const auto& index = payload.at("monitorIndex");
      if (!index.is_number_integer() || index < -1 || index > 31) { out.error = "monitorIndex"; return out; }
      out.monitor_index = index.get<int>();
    }
    out.ok = true; out.action = Action::SetBrightness; out.level = level.get<int>();
  } else if (cmd == "hibernate" || cmd == "sleep" || cmd == "status_refresh") {
    if (payload.size() != 0) { out.error = "payload"; return out; }
    out.ok = true;
    out.action = cmd == "hibernate" ? Action::Hibernate
               : cmd == "sleep" ? Action::Sleep
               : Action::StatusRefresh;
  } else if (cmd == "wake" || cmd == "schedule_create") {
    // 允许键：at（本地墙钟表达式）/ countdownSec（秒）/ action（schedule_create）/ label。
    for (auto it = payload.begin(); it != payload.end(); ++it) {
      const std::string key = it.key();
      if (key != "at" && key != "countdownSec" && key != "action" && key != "label") {
        out.error = "payload"; return out;
      }
    }
    if (cmd == "schedule_create") {
      if (!payload.contains("action") || !payload.at("action").is_string()) { out.error = "action"; return out; }
      const std::string action = payload.at("action").get<std::string>();
      if (action != "hibernate" && action != "sleep" && action != "wake") { out.error = "action"; return out; }
      out.action_str = action;
    }
    if (payload.contains("at")) {
      const auto& at = payload.at("at");
      if (!at.is_string()) { out.error = "at"; return out; }
      out.at = at.get<std::string>();
    }
    if (payload.contains("countdownSec")) {
      const auto& sec = payload.at("countdownSec");
      if (!sec.is_number_integer() || sec < 0 || sec > 86400) { out.error = "countdownSec"; return out; }
      out.countdown_sec = sec.get<int>();
    }
    if (payload.contains("label")) {
      const auto& label = payload.at("label");
      if (!label.is_string()) { out.error = "label"; return out; }
      out.label = label.get<std::string>();
    }
    // 至少要有一个时间来源；两者都给时以 at 为准。
    if (out.at.empty() && out.countdown_sec == 0) { out.error = "time"; return out; }
    out.ok = true;
    out.action = cmd == "wake" ? Action::Wake : Action::ScheduleCreate;
  } else if (cmd == "schedule_cancel") {
    if (payload.size() != 1 || !payload.contains("id")) { out.error = "payload"; return out; }
    const auto& id = payload.at("id");
    if (!id.is_string()) { out.error = "id"; return out; }
    out.ok = true; out.action = Action::ScheduleCancel; out.id = id.get<std::string>();
  } else if (cmd == "set_wake_keep_awake") {
    if (payload.size() != 1 || !payload.contains("minutes")) { out.error = "payload"; return out; }
    const auto& minutes = payload.at("minutes");
    if (!minutes.is_number_integer() || minutes < 0 || minutes > 720) { out.error = "minutes"; return out; }
    out.ok = true; out.action = Action::SetWakeKeepAwake; out.minutes = minutes.get<int>();
  } else if (cmd == "program_start" || cmd == "program_stop") {
    if (payload.size() != 1 || !payload.contains("program_id")) { out.error = "payload"; return out; }
    const auto& pid = payload.at("program_id");
    if (!pid.is_string() || pid.get<std::string>().empty()) { out.error = "program_id"; return out; }
    out.ok = true;
    out.action = cmd == "program_start" ? Action::ProgramStart : Action::ProgramStop;
    out.program_id = pid.get<std::string>();
  } else if (cmd == "program_schedule_upsert") {
    // 只允许 program_id + trigger：数据库迁移（202612030004_remote_v2_program.sql）的负载
    // 白名单就是这两个键，多带 label / 时间字段会在入队前被判 invalid payload。客户端提前
    // 拒绝是为了让回执直接给 failed，而不是让一条注定失败的命令占掉队列与限额。
    if (payload.size() != 2 || !payload.contains("program_id") || !payload.contains("trigger")) {
      out.error = "payload"; return out;
    }
    if (!payload.at("program_id").is_string()) { out.error = "program_id"; return out; }
    const auto& trigger = payload.at("trigger");
    if (!trigger.is_string()) { out.error = "trigger"; return out; }
    out.trigger = trigger.get<std::string>();
    if (out.trigger != "once" && out.trigger != "daily" && out.trigger != "weekly") { out.error = "trigger"; return out; }
    out.program_id = payload.at("program_id").get<std::string>();
    out.ok = true; out.action = Action::ProgramScheduleUpsert;
  } else if (cmd == "program_schedule_delete") {
    if (payload.size() != 1 || !payload.contains("schedule_id")) { out.error = "payload"; return out; }
    const auto& sid = payload.at("schedule_id");
    if (!sid.is_string()) { out.error = "schedule_id"; return out; }
    out.ok = true; out.action = Action::ProgramScheduleDelete; out.schedule_id = sid.get<std::string>();
  } else if (cmd == "program_config_upsert" || cmd == "program_config_delete") {
    // 同样按数据库白名单收窄：只认 program_id + config_revision，name / executable_path
    // 之类的配置字段不能随这条命令下发（数据库会整条判 invalid payload）。
    if (payload.size() != 2 || !payload.contains("program_id") || !payload.contains("config_revision")) {
      out.error = "payload"; return out;
    }
    const auto& pid = payload.at("program_id");
    if (!pid.is_string()) { out.error = "program_id"; return out; }
    const auto& rev = payload.at("config_revision");
    if (!rev.is_number_integer() || rev < 0) { out.error = "config_revision"; return out; }
    out.ok = true;
    out.action = cmd == "program_config_upsert" ? Action::ProgramConfigUpsert : Action::ProgramConfigDelete;
    out.program_id = pid.get<std::string>();
    out.config_revision = rev.get<int>();
  } else if (cmd == "set_thermal_guard") {
    // enabled 必需；可选 cpu_max_c / gpu_max_c / fan_max_rpm / notify_sec / action。
    if (payload.size() < 1 || !payload.contains("enabled")) { out.error = "payload"; return out; }
    const auto& enabled = payload.at("enabled");
    if (!enabled.is_boolean()) { out.error = "enabled"; return out; }
    out.guard_enabled = enabled.get<bool>();
    int* fields[] = {&out.cpu_max_c, &out.gpu_max_c, &out.fan_max_rpm, &out.notify_sec};
    const char* names[] = {"cpu_max_c", "gpu_max_c", "fan_max_rpm", "notify_sec"};
    for (int i = 0; i < 4; ++i) {
      if (payload.contains(names[i])) {
        const auto& v = payload.at(names[i]);
        if (!v.is_number_integer() || v.get<int>() < 0) { out.error = names[i]; return out; }
        *fields[i] = v.get<int>();
      }
    }
    if (payload.contains("action")) {
      const auto& a = payload.at("action");
      if (!a.is_string()) { out.error = "action"; return out; }
      out.guard_action = a.get<std::string>();
      if (out.guard_action != "hibernate" && out.guard_action != "sleep") { out.error = "action"; return out; }
    }
    out.ok = true; out.action = Action::SetThermalGuard;
  } else if (cmd == "kill_process") {
    // pid + expected_name 必需；PID 0 / 4 由执行侧拒绝（系统进程）。
    if (payload.size() != 2 || !payload.contains("pid") || !payload.contains("expected_name")) {
      out.error = "payload"; return out;
    }
    const auto& pid = payload.at("pid");
    // is_number_unsigned 对 int 构造的 JSON 为 false；用整数 + 非负判定（0 / 4 由执行侧拒绝）。
    if (!pid.is_number_integer() || pid.get<int64_t>() < 0) { out.error = "pid"; return out; }
    const auto& want_name = payload.at("expected_name");
    if (!want_name.is_string() || want_name.get<std::string>().empty()) { out.error = "expected_name"; return out; }
    out.ok = true; out.action = Action::KillProcess;
    out.pid = pid.get<uint32_t>();
    out.expected_name = want_name.get<std::string>();
  } else if (cmd == "set_input_lock") {
    // mouse / keyboard 必需（至少一个为真的请求才启用；两者都假 = 解除）。
    if (payload.size() > 3 || !payload.contains("mouse") || !payload.contains("keyboard")) {
      out.error = "payload"; return out;
    }
    const auto& mouse = payload.at("mouse");
    if (!mouse.is_boolean()) { out.error = "mouse"; return out; }
    const auto& keyboard = payload.at("keyboard");
    if (!keyboard.is_boolean()) { out.error = "keyboard"; return out; }
    out.lock_mouse = mouse.get<bool>();
    out.lock_keyboard = keyboard.get<bool>();
    if (payload.contains("minutes")) {
      const auto& minutes = payload.at("minutes");
      if (!minutes.is_number_integer() || minutes < 1 || minutes > 120) { out.error = "minutes"; return out; }
      out.lock_minutes = minutes.get<int>();
    }
    out.ok = true; out.action = Action::SetInputLock;
  } else {
    out.error = "unknown_command";
  }
  return out;
}

// 执行结果 → 回执状态。倒计时已开始 / 已受理都算 succeeded；找不到资源算 failed；
// 超时算 expired；进程中断后只补 unknown。
enum class Exec { Ok, Failed };
inline const char* receipt_status(Exec exec, bool expired) {
  if (expired) return "expired";
  return exec == Exec::Ok ? "succeeded" : "failed";
}

// 回执结果（小对象，进 ack_command_v2 的 p_result 与 list_commands_v2 历史）。
// 失败时带简短原因，成功时带执行回读（如新音量、显示器列表），未知时空。
inline Json result_payload(Exec exec, const std::string& detail = {}) {
  Json r = Json::object();
  if (exec == Exec::Failed) r["reason"] = detail.empty() ? "failed" : detail;
  return r;
}

// 通用交付状态机：先落盘 unknown，再执行，再落盘终态。进程中断后同一命令只补回执。
//   session   会话（含 receipts），就地更新
//   save      持久化整个 session，失败返回 false（调用方报「回执写入失败」）
//   exec      执行动作，返回 true=成功 false=失败；成功时把回读内容写进 result
//            （如显示器列表、诊断数据；不需要回读就留空）。expired 判定由调用方在 exec 前算好
inline bool process_delivery(Json& session, const Json& command, const std::string& id,
                              int64_t expires, const std::function<int64_t()>& now,
                              const std::function<bool(const Json&)>& save,
                              const std::function<bool(const Parsed&, Json&)>& exec) {
  if (!command.is_object()) return false;
  auto next = session;
  auto& receipts = next.at("receipts");
  auto commit = [&]() {
    if (!save(next)) return false;
    session = next;
    return true;
  };
  if (receipts.contains(id)) {
    receipts[id]["sent"] = false;
    return commit();
  }
  const int64_t received = now();
  for (auto it = receipts.begin(); it != receipts.end();) {
    if (it.value().at("sent") == true && it.value().at("expires") <= received) it = receipts.erase(it);
    else ++it;
  }
  if (receipts.size() >= 4096) return false;
  auto& receipt = receipts[id];
  receipt = {{"status", "failed"}, {"sent", false}, {"expires", expires}};
  if (expires <= received) { receipt["status"] = "expired"; return commit(); }
  const Parsed parsed = parse(command);
  if (!parsed.ok) { receipt["status"] = "failed"; receipt["result"] = result_payload(Exec::Failed, parsed.error); return commit(); }
  receipt["status"] = "unknown";
  if (!commit()) return false;
  if (expires <= now()) receipt["status"] = "expired";
  else {
    Json exec_result;
    const bool ok = exec(parsed, exec_result);
    receipt["status"] = receipt_status(ok ? Exec::Ok : Exec::Failed, false);
    if (ok) {
      if (!exec_result.empty()) receipt["result"] = std::move(exec_result);
    } else {
      receipt["result"] = result_payload(Exec::Failed, parsed.error);
    }
  }
  return commit();
}

}  // namespace gui::remote
