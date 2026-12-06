// 单元测试：远控命令解析与回执分发（gui/remote_dispatch.h）。
//
// 为什么单独钉死：这条链路的错误在离屏截图和无硬件机器上根本看不出来 ——
// 音量越界（0.5、101）被当成合法、未知命令回执成 succeeded、进程中断后重复执行，
// 都只能靠断言兜住。这里覆盖合法负载、越界/未知命令、回执状态映射与中断补发。
#include <cstdio>
#include <string>

#include "gui/remote_dispatch.h"

namespace {

int g_fail = 0;

#define CHECK(cond, name)                                                     \
  do {                                                                        \
    if (cond) {                                                               \
      std::printf("[PASS] %s\n", name);                                       \
    } else {                                                                  \
      std::printf("[FAIL] %s\n", name);                                       \
      ++g_fail;                                                                \
    }                                                                         \
  } while (0)

using gui::remote::Action;
using gui::remote::Exec;
using gui::remote::Json;
using gui::remote::Parsed;
using gui::remote::parse;
using gui::remote::process_delivery;
using gui::remote::receipt_status;
using gui::remote::result_payload;

Json cmd(const char* name, const Json& payload) {
  return Json::object({{"command", name}, {"payload", payload}});
}

void test_parse() {
  CHECK(parse(cmd("volume_set", {{"level", 50}})).ok, "volume_set 合法");
  CHECK(parse(cmd("volume_set", {{"level", 0}})).level == 0, "volume_set 0");
  CHECK(parse(cmd("volume_set", {{"level", 100}})).level == 100, "volume_set 100");
  CHECK(!parse(cmd("volume_set", {{"level", 101}})).ok, "volume_set 越界");
  CHECK(!parse(cmd("volume_set", {{"level", -1}})).ok, "volume_set 负数");
  CHECK(!parse(cmd("volume_set", {{"level", 0.5}})).ok, "volume_set 小数");
  CHECK(!parse(cmd("volume_set", {{"level", 10}, {"extra", 1}})).ok, "volume_set 多余字段");
  CHECK(!parse(cmd("volume_set", {{"level", "10"}})).ok, "volume_set 字符串");
  CHECK(!parse(cmd("volume_set", {})).ok, "volume_set 缺字段");

  CHECK(parse(cmd("volume_step", {{"delta", 5}})).ok, "volume_step 合法");
  CHECK(parse(cmd("volume_step", {{"delta", -100}})).delta == -100, "volume_step -100");
  CHECK(parse(cmd("volume_step", {{"delta", 100}})).delta == 100, "volume_step 100");
  CHECK(!parse(cmd("volume_step", {{"delta", 101}})).ok, "volume_step 越界");
  CHECK(!parse(cmd("volume_step", {{"delta", 0.5}})).ok, "volume_step 小数");
  CHECK(!parse(cmd("volume_step", {})).ok, "volume_step 缺 delta");

  CHECK(parse(cmd("volume_mute", Json::object())).ok, "volume_mute 空对象切换");
  CHECK(parse(cmd("volume_mute", Json::object())).action == Action::VolumeMute, "volume_mute 动作");
  CHECK(parse(cmd("volume_mute", {{"mute", true}})).mute_set, "volume_mute 带 mute");
  CHECK(parse(cmd("volume_mute", {{"mute", true}})).mute, "volume_mute true");
  CHECK(!parse(cmd("volume_mute", {{"mute", "true"}})).ok, "volume_mute 非布尔");
  CHECK(!parse(cmd("volume_mute", {{"mute", true}, {"x", 1}})).ok, "volume_mute 多余字段");

  CHECK(!parse(cmd("shutdown", {})).ok, "shutdown 永不恢复");

  CHECK(parse(cmd("monitor_off", Json::object())).action == Action::MonitorOff, "monitor_off 动作");
  CHECK(parse(cmd("monitor_on", Json::object())).action == Action::MonitorOn, "monitor_on 动作");
  CHECK(parse(cmd("get_brightness", Json::object())).action == Action::GetBrightness, "get_brightness 动作");
  CHECK(parse(cmd("diagnose_power", Json::object())).action == Action::DiagnosePower, "diagnose_power 动作");
  CHECK(!parse(cmd("monitor_off", {{"x", 1}})).ok, "monitor_off 拒绝多余字段");
  CHECK(!parse(cmd("get_brightness", {{"level", 10}})).ok, "get_brightness 拒绝多余字段");

  CHECK(parse(cmd("set_brightness", {{"level", 40}})).ok, "set_brightness 合法");
  CHECK(parse(cmd("set_brightness", {{"level", 40}})).level == 40, "set_brightness level");
  CHECK(parse(cmd("set_brightness", {{"level", 40}})).monitor_index == -1, "set_brightness 缺省全部屏");
  CHECK(parse(cmd("set_brightness", {{"level", 40}, {"monitorIndex", 2}})).monitor_index == 2, "set_brightness 指定屏");
  CHECK(!parse(cmd("set_brightness", {{"level", 101}})).ok, "set_brightness 越界");
  CHECK(!parse(cmd("set_brightness", {{"level", 40}, {"monitorIndex", 32}})).ok, "set_brightness monitorIndex 越界");
  CHECK(!parse(cmd("set_brightness", {{"level", 40}, {"x", 1}})).ok, "set_brightness 多余字段");

  CHECK(!parse(Json::object({{"payload", {}}})).ok, "缺 command");
  CHECK(!parse(Json::object({{"command", "volume_set"}})).ok, "缺 payload");
}

void test_parse_power() {
  CHECK(parse(cmd("hibernate", Json::object())).action == Action::Hibernate, "hibernate 动作");
  CHECK(parse(cmd("sleep", Json::object())).action == Action::Sleep, "sleep 动作");
  CHECK(parse(cmd("status_refresh", Json::object())).action == Action::StatusRefresh, "status_refresh 动作");
  CHECK(!parse(cmd("hibernate", {{"x", 1}})).ok, "hibernate 拒绝多余字段");

  CHECK(!parse(cmd("wake", Json::object())).ok, "wake 空对象缺时间拒绝");
  CHECK(parse(cmd("wake", {{"at", "08:30"}})).action == Action::Wake, "wake 动作");
  CHECK(parse(cmd("wake", {{"at", "08:30"}})).ok, "wake 带 at");
  CHECK(parse(cmd("wake", {{"at", "08:30"}})).at == "08:30", "wake at 提取");
  CHECK(parse(cmd("wake", {{"countdownSec", 300}})).countdown_sec == 300, "wake countdownSec 提取");
  CHECK(parse(cmd("wake", {{"label", "明早唤醒"}})).label == "明早唤醒", "wake label 提取");
  CHECK(!parse(cmd("wake", {{"x", 1}})).ok, "wake 拒绝未知字段");
  CHECK(!parse(cmd("wake", {{"at", 123}})).ok, "wake at 必须字符串");
  CHECK(!parse(cmd("wake", {{"countdownSec", -1}})).ok, "wake countdownSec 越界");

  CHECK(parse(cmd("schedule_create", {{"action", "hibernate"},{"at", "22:00"}})).action == Action::ScheduleCreate, "schedule_create 动作");
  CHECK(parse(cmd("schedule_create", {{"action", "hibernate"},{"at", "22:00"}})).action_str == "hibernate", "schedule_create action 提取");
  CHECK(parse(cmd("schedule_create", {{"action", "sleep"},{"countdownSec", 600}})).ok, "schedule_create countdownSec");
  CHECK(parse(cmd("schedule_create", {{"action", "wake"},{"at", "07:00"},{"label", "起床"}})).label == "起床", "schedule_create label");
  CHECK(!parse(cmd("schedule_create", {{"at", "22:00"}})).ok, "schedule_create 缺 action");
  CHECK(!parse(cmd("schedule_create", {{"action", "shutdown"},{"at", "22:00"}})).ok, "schedule_create 非法 action");
  CHECK(!parse(cmd("schedule_create", {{"action", "hibernate"}})).ok, "schedule_create 缺时间");
  CHECK(!parse(cmd("schedule_create", {{"action", "hibernate"},{"at", "22:00"},{"x", 1}})).ok, "schedule_create 拒绝未知字段");

  CHECK(parse(cmd("schedule_cancel", {{"id", "abc"}})).action == Action::ScheduleCancel, "schedule_cancel 动作");
  CHECK(parse(cmd("schedule_cancel", {{"id", "abc"}})).id == "abc", "schedule_cancel id");
  CHECK(!parse(cmd("schedule_cancel", Json::object())).ok, "schedule_cancel 缺 id");
  CHECK(!parse(cmd("schedule_cancel", {{"id", 123}})).ok, "schedule_cancel id 非字符串");

  CHECK(parse(cmd("set_wake_keep_awake", {{"minutes", 30}})).action == Action::SetWakeKeepAwake, "set_wake_keep_awake 动作");
  CHECK(parse(cmd("set_wake_keep_awake", {{"minutes", 30}})).minutes == 30, "set_wake_keep_awake minutes");
  CHECK(!parse(cmd("set_wake_keep_awake", {{"minutes", 721}})).ok, "set_wake_keep_awake 越界");
  CHECK(!parse(cmd("set_wake_keep_awake", {{"minutes", 0.5}})).ok, "set_wake_keep_awake 小数");
  CHECK(!parse(cmd("set_wake_keep_awake", Json::object())).ok, "set_wake_keep_awake 缺 minutes");
}

void test_parse_program() {
  CHECK(parse(cmd("program_start", {{"program_id", "notepad"}})).action == Action::ProgramStart, "program_start 动作");
  CHECK(parse(cmd("program_start", {{"program_id", "notepad"}})).program_id == "notepad", "program_start id 提取");
  CHECK(parse(cmd("program_stop", {{"program_id", "notepad"}})).action == Action::ProgramStop, "program_stop 动作");
  CHECK(!parse(cmd("program_start", Json::object())).ok, "program_start 缺 program_id");
  CHECK(!parse(cmd("program_start", {{"program_id", 123}})).ok, "program_start program_id 非字符串");
  CHECK(!parse(cmd("program_start", {{"program_id", ""}})).ok, "program_start program_id 空串");
  CHECK(!parse(cmd("program_start", {{"program_id", "x"}, {"y", 1}})).ok, "program_start 多余字段");

  CHECK(parse(cmd("program_schedule_upsert", {{"program_id", "p1"},{"trigger", "daily"}})).action == Action::ProgramScheduleUpsert, "program_schedule_upsert 动作");
  CHECK(parse(cmd("program_schedule_upsert", {{"program_id", "p1"},{"trigger", "daily"}})).trigger == "daily", "trigger 提取");
  CHECK(parse(cmd("program_schedule_upsert", {{"program_id", "p1"},{"trigger", "weekly"}})).ok, "trigger weekly 客户端放行");
  CHECK(!parse(cmd("program_schedule_upsert", {{"trigger", "daily"}})).ok, "program_schedule_upsert 缺 program_id");
  CHECK(!parse(cmd("program_schedule_upsert", {{"program_id", "p1"}})).ok, "program_schedule_upsert 缺 trigger");
  CHECK(!parse(cmd("program_schedule_upsert", {{"program_id", "p1"},{"trigger", "hourly"}})).ok, "trigger 非法值");
  // 数据库白名单只有 program_id + trigger：label / once_at_ms 等曾经在客户端被放行，
  // 结果整条命令在入队前被判 invalid payload —— 客户端必须同步拒绝，不能发出注定失败的命令。
  CHECK(!parse(cmd("program_schedule_upsert", {{"program_id", "p1"},{"trigger", "daily"},{"label", "x"}})).ok, "program_schedule_upsert 拒绝 label");
  CHECK(!parse(cmd("program_schedule_upsert", {{"program_id", "p1"},{"trigger", "daily"},{"weekdays", 1}})).ok, "program_schedule_upsert 拒绝 weekdays");

  CHECK(parse(cmd("program_schedule_delete", {{"schedule_id", "s1"}})).action == Action::ProgramScheduleDelete, "program_schedule_delete 动作");
  CHECK(parse(cmd("program_schedule_delete", {{"schedule_id", "s1"}})).schedule_id == "s1", "schedule_id 提取");
  CHECK(!parse(cmd("program_schedule_delete", Json::object())).ok, "program_schedule_delete 缺 schedule_id");
  CHECK(!parse(cmd("program_schedule_delete", {{"schedule_id", 1}})).ok, "schedule_id 非字符串");

  CHECK(parse(cmd("program_config_upsert", {{"program_id", "p1"},{"config_revision", 3}})).action == Action::ProgramConfigUpsert, "program_config_upsert 动作");
  CHECK(parse(cmd("program_config_upsert", {{"program_id", "p1"},{"config_revision", 3}})).config_revision == 3, "config_revision 提取");
  CHECK(parse(cmd("program_config_delete", {{"program_id", "p1"},{"config_revision", 3}})).action == Action::ProgramConfigDelete, "program_config_delete 动作");
  CHECK(!parse(cmd("program_config_upsert", {{"program_id", "p1"}})).ok, "program_config_upsert 缺 config_revision");
  CHECK(!parse(cmd("program_config_upsert", {{"program_id", "p1"},{"config_revision", 0.5}})).ok, "config_revision 小数");
  // 同上：name / executable_path 之类的配置字段不能随本命令下发（数据库整条拒绝）。
  CHECK(!parse(cmd("program_config_upsert", {{"program_id", "p1"},{"config_revision", 3},{"name", "x"}})).ok, "program_config_upsert 拒绝配置字段");
  CHECK(!parse(cmd("program_config_delete", {{"config_revision", 3}})).ok, "program_config_delete 缺 program_id");
}

void test_parse_dangerous() {
  CHECK(parse(cmd("set_thermal_guard", {{"enabled", true}})).action == Action::SetThermalGuard, "set_thermal_guard 动作");
  CHECK(parse(cmd("set_thermal_guard", {{"enabled", true}})).guard_enabled, "guard_enabled 提取");
  CHECK(parse(cmd("set_thermal_guard", {{"enabled", true},{"cpu_max_c", 85},{"gpu_max_c", 80},{"notify_sec", 30}})).cpu_max_c == 85, "cpu_max_c 提取");
  CHECK(parse(cmd("set_thermal_guard", {{"enabled", true},{"action", "sleep"}})).guard_action == "sleep", "guard_action 提取");
  CHECK(!parse(cmd("set_thermal_guard", Json::object())).ok, "set_thermal_guard 缺 enabled");
  CHECK(!parse(cmd("set_thermal_guard", {{"enabled", "true"}})).ok, "enabled 非布尔");
  CHECK(!parse(cmd("set_thermal_guard", {{"enabled", true},{"action", "reboot"}})).ok, "guard_action 非法");
  CHECK(!parse(cmd("set_thermal_guard", {{"enabled", true},{"cpu_max_c", 85.5}})).ok, "cpu_max_c 小数");

  CHECK(parse(cmd("kill_process", {{"pid", 1234},{"expected_name", "notepad.exe"}})).action == Action::KillProcess, "kill_process 动作");
  CHECK(parse(cmd("kill_process", {{"pid", 1234},{"expected_name", "notepad.exe"}})).pid == 1234, "pid 提取");
  CHECK(parse(cmd("kill_process", {{"pid", 1234},{"expected_name", "notepad.exe"}})).expected_name == "notepad.exe", "expected_name 提取");
  CHECK(!parse(cmd("kill_process", {{"pid", 1234}})).ok, "kill_process 缺 expected_name");
  CHECK(!parse(cmd("kill_process", {{"expected_name", "x"}})).ok, "kill_process 缺 pid");
  CHECK(!parse(cmd("kill_process", {{"pid", 1234},{"expected_name", ""}})).ok, "expected_name 空串");
  CHECK(!parse(cmd("kill_process", {{"pid", -1},{"expected_name", "x"}})).ok, "pid 负数");

  CHECK(parse(cmd("set_input_lock", {{"mouse", true},{"keyboard", false}})).action == Action::SetInputLock, "set_input_lock 动作");
  CHECK(parse(cmd("set_input_lock", {{"mouse", true},{"keyboard", false}})).lock_mouse, "lock_mouse 提取");
  CHECK(parse(cmd("set_input_lock", {{"mouse", false},{"keyboard", true},{"minutes", 30}})).lock_keyboard, "lock_keyboard 提取");
  CHECK(parse(cmd("set_input_lock", {{"mouse", false},{"keyboard", true},{"minutes", 30}})).lock_minutes == 30, "lock_minutes 提取");
  CHECK(parse(cmd("set_input_lock", {{"mouse", false},{"keyboard", false}})).ok, "两者都假 = 解除");
  CHECK(!parse(cmd("set_input_lock", {{"mouse", true}})).ok, "set_input_lock 缺 keyboard");
  CHECK(!parse(cmd("set_input_lock", {{"mouse", "true"},{"keyboard", false}})).ok, "mouse 非布尔");
  CHECK(!parse(cmd("set_input_lock", {{"mouse", true},{"keyboard", false},{"minutes", 0}})).ok, "minutes 越界");
  CHECK(!parse(cmd("set_input_lock", {{"mouse", true},{"keyboard", false},{"minutes", 200}})).ok, "minutes 超上限");
}

void test_receipt_status() {
  CHECK(std::string(receipt_status(Exec::Ok, false)) == "succeeded", "成功");
  CHECK(std::string(receipt_status(Exec::Failed, false)) == "failed", "失败");
  CHECK(std::string(receipt_status(Exec::Ok, true)) == "expired", "超时优先");
  CHECK(std::string(receipt_status(Exec::Failed, true)) == "expired", "超时优先（失败）");
}

void test_result_payload() {
  CHECK(result_payload(Exec::Ok).empty(), "成功无结果");
  CHECK(result_payload(Exec::Failed, "no_device").at("reason") == "no_device", "失败带原因");
  CHECK(result_payload(Exec::Failed).at("reason") == "failed", "失败默认原因");
}

// 中断补发：同一 command_id 第二次进来只标 sent=false，不重复执行。
void test_redelivery() {
  Json session = Json::object({{"receipts", Json::object()}});
  int execs = 0;
  const auto save = [](const Json&) { return true; };
  const auto now = [] { return 1000; };
  const auto exec = [&](const Parsed&, Json&) { ++execs; return true; };
  const Json command = cmd("volume_set", {{"level", 30}});
  CHECK(process_delivery(session, command, "c1", 2000, now, save, exec), "首次交付");
  CHECK(execs == 1, "首次执行一次");
  CHECK(session.at("receipts").at("c1").at("status") == "succeeded", "首次回执 succeeded");
  CHECK(process_delivery(session, command, "c1", 2000, now, save, exec), "重复交付");
  CHECK(execs == 1, "重复交付不重复执行");
  CHECK(session.at("receipts").at("c1").at("sent") == false, "重复交付标 sent=false");
}

// 超时命令：先落盘 expired，不执行。
void test_expired() {
  Json session = Json::object({{"receipts", Json::object()}});
  int execs = 0;
  const auto save = [](const Json&) { return true; };
  const auto now = [] { return 5000; };
  const auto exec = [&](const Parsed&, Json&) { ++execs; return true; };
  CHECK(process_delivery(session, cmd("volume_set", {{"level", 30}}), "c2", 4000, now, save, exec), "超时交付");
  CHECK(execs == 0, "超时不执行");
  CHECK(session.at("receipts").at("c2").at("status") == "expired", "超时回执 expired");
}

// 非法负载：回执 failed + 原因，不执行。
void test_invalid() {
  Json session = Json::object({{"receipts", Json::object()}});
  int execs = 0;
  const auto save = [](const Json&) { return true; };
  const auto now = [] { return 1000; };
  const auto exec = [&](const Parsed&, Json&) { ++execs; return true; };
  CHECK(process_delivery(session, cmd("volume_set", {{"level", 200}}), "c3", 2000, now, save, exec), "越界交付");
  CHECK(execs == 0, "越界不执行");
  CHECK(session.at("receipts").at("c3").at("status") == "failed", "越界回执 failed");
  CHECK(session.at("receipts").at("c3").at("result").at("reason") == "level", "越界带原因");
}

// 执行失败：回执 failed。
void test_exec_failed() {
  Json session = Json::object({{"receipts", Json::object()}});
  const auto save = [](const Json&) { return true; };
  const auto now = [] { return 1000; };
  const auto exec = [](const Parsed&, Json&) { return false; };
  CHECK(process_delivery(session, cmd("volume_mute", {{"mute", true}}), "c4", 2000, now, save, exec), "静音交付");
  CHECK(session.at("receipts").at("c4").at("status") == "failed", "执行失败回执 failed");
}

}  // namespace

int main() {
  test_parse();
  test_parse_power();
  test_parse_program();
  test_parse_dangerous();
  test_receipt_status();
  test_result_payload();
  test_redelivery();
  test_expired();
  test_invalid();
  test_exec_failed();
  if (g_fail != 0) {
    std::printf("%d 项失败\n", g_fail);
    return 1;
  }
  std::printf("全部通过\n");
  return 0;
}
