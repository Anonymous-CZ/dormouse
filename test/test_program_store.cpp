#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

#include "program_store.h"

namespace {

int g_fail = 0;

// 夹具写到构建目录（ctest 的运行工作目录）而不是 %TEMP%：
// 程序镜像位于工作区内时，受限环境不允许进程往 %TEMP% 写文件，于是夹具创建失败、
// validate_profile 误判「exe 不存在」，导致多条断言假失败。构建目录与测试程序同在
// 可写区域，测试跑完再清理，无需改动 TEMP 环境变量。
std::filesystem::path fixture_executable() {
  return std::filesystem::current_path() / "dormouse-program-store-test.exe";
}

#define CHECK(condition, name)                                               \
  do {                                                                       \
    if (condition) {                                                         \
      std::printf("[PASS] %s\n", name);                                    \
    } else {                                                                 \
      std::printf("[FAIL] %s\n", name);                                    \
      ++g_fail;                                                              \
    }                                                                        \
  } while (0)

program_store::ProgramProfile sample_profile() {
  const auto executable = fixture_executable();
  std::ofstream(executable, std::ios::binary | std::ios::trunc).put('\0');

  program_store::ProgramProfile profile;
  profile.id = "editor";
  profile.name = "Editor";
  profile.executable_path = executable.wstring();
  profile.process_name = "editor.exe";
  profile.graceful_close_timeout_sec = 30;
  return profile;
}

void test_profile_validation() {
  auto profile = sample_profile();
  CHECK(program_store::validate_profile(profile).ok, "accepts absolute exe path");

  profile.executable_path = L"editor.exe";
  CHECK(!program_store::validate_profile(profile).ok, "rejects relative executable path");

  profile = sample_profile();
  profile.graceful_close_timeout_sec = 31;
  CHECK(!program_store::validate_profile(profile).ok, "rejects close timeout over 30 seconds");
}

void test_json_round_trip() {
  program_store::Store store;
  auto profile = sample_profile();
  profile.close_before_hibernate = true;
  profile.close_before_sleep = true;
  profile.config_revision = 7;
  store.profiles.push_back(profile);

  program_store::ProgramSchedule schedule;
  schedule.id = "weekday-start";
  schedule.program_id = "editor";
  schedule.operation = program_store::ProgramOperation::Start;
  schedule.trigger = program_store::Trigger::Weekly;
  schedule.local_time = "09:30";
  schedule.weekdays = (1u << 1) | (1u << 3) | (1u << 5);
  schedule.next_run_at_ms = 1767259800000LL;
  schedule.label = "weekday work schedule";
  store.schedules.push_back(schedule);

  const auto restored = program_store::from_json(program_store::to_json(store));
  CHECK(restored.profiles.size() == 1 && restored.profiles.front().id == "editor",
        "preserves profile id through JSON round trip");
  CHECK(restored.profiles.size() == 1 && restored.profiles.front().close_before_hibernate &&
            restored.profiles.front().close_before_sleep &&
            restored.profiles.front().config_revision == 7,
        "preserves power close policy and config revision through JSON round trip");
  CHECK(restored.schedules.size() == 1 &&
            restored.schedules.front().trigger == program_store::Trigger::Weekly &&
            restored.schedules.front().weekdays == schedule.weekdays &&
            restored.schedules.front().label == "weekday work schedule",
        "preserves weekly schedule through JSON round trip");
}

void test_legacy_profile_defaults() {
  auto profile = sample_profile();
  nlohmann::json legacy{{"version", 1},
                        {"profiles", {{{"id", profile.id},
                                       {"name", profile.name},
                                       {"executablePath", std::filesystem::path(profile.executable_path).u8string()}}}}};
  const auto restored = program_store::from_json(legacy);
  CHECK(restored.profiles.size() == 1 && !restored.profiles.front().close_before_hibernate &&
            !restored.profiles.front().close_before_sleep &&
            restored.profiles.front().config_revision == 0,
        "defaults missing power close policy and revision for legacy profiles");
}

void test_remote_payload_validation() {
  CHECK(program_store::remote_command_payload_valid(
            "program_start", {{"program_id", "editor"}}),
        "accepts program start with profile id only");
  CHECK(!program_store::remote_command_payload_valid(
            "program_start", {{"program_id", "editor"}, {"path", "C:\\Tools\\editor.exe"}}),
        "rejects remote executable path");
    CHECK(!program_store::remote_command_payload_valid(
        "program_schedule_upsert", {{"program_id", "editor"}, {"operation", "start"}, {"trigger", "daily"}}),
      "rejects recurring program schedule without local time");
    CHECK(!program_store::remote_command_payload_valid(
        "program_schedule_upsert", {{"program_id", "editor"}, {"operation", "start"}, {"trigger", "cron"}}),
      "rejects unsupported program schedule trigger");
    // 3.14.0：weekdays（工作日）与 repeat_count（剩余次数）。
    CHECK(program_store::remote_command_payload_valid(
              "program_schedule_upsert", {{"program_id", "editor"}, {"operation", "stop"},
                                          {"trigger", "weekdays"}, {"local_time", "22:00"}}),
          "accepts weekdays trigger with local time");
    CHECK(program_store::remote_command_payload_valid(
              "program_schedule_upsert",
              {{"program_id", "editor"}, {"operation", "start"}, {"trigger", "daily"},
               {"local_time", "07:30"}, {"repeat_count", 3}}),
          "accepts weekly repeat count on a daily schedule");
    CHECK(program_store::remote_command_payload_valid(
              "program_schedule_upsert",
              {{"program_id", "editor"}, {"operation", "start"}, {"trigger", "weekly"},
               {"local_time", "07:30"}, {"weekdays", 42}, {"repeat_count", 0}}),
          "accepts weekly mask plus explicit unlimited count");
    CHECK(!program_store::remote_command_payload_valid(
              "program_schedule_upsert",
              {{"program_id", "editor"}, {"operation", "start"}, {"trigger", "weekly"},
               {"local_time", "07:30"}, {"weekdays", 0}}),
          "rejects weekly schedule without any selected weekday");
    CHECK(!program_store::remote_command_payload_valid(
              "program_schedule_upsert",
              {{"program_id", "editor"}, {"operation", "start"}, {"trigger", "weekly"},
               {"local_time", "07:30"}, {"weekdays", 300}}),
          "rejects out-of-range weekday mask");
    CHECK(!program_store::remote_command_payload_valid(
              "program_schedule_upsert",
              {{"program_id", "editor"}, {"operation", "start"}, {"trigger", "daily"},
               {"local_time", "07:30"}, {"repeat_count", -1}}),
          "rejects negative repeat count");
    CHECK(!program_store::remote_command_payload_valid(
              "program_schedule_upsert",
              {{"program_id", "editor"}, {"operation", "start"}, {"trigger", "daily"},
               {"local_time", "07:30"}, {"repeat_count", "3"}}),
          "rejects non-numeric repeat count");
  CHECK(!program_store::remote_command_payload_valid(
            "program_config_upsert", {{"program_id", "editor"}, {"path", "C:\\app.exe"}}),
        "rejects unknown remote program config field");
  CHECK(program_store::remote_command_payload_valid(
            "program_config_delete", {{"program_id", "editor"}, {"config_revision", 2}}),
        "accepts remote program config delete payload");
}

      void test_next_run_calculation() {
        program_store::ProgramSchedule daily;
        daily.trigger = program_store::Trigger::Daily;
        daily.local_time = "09:30";
        CHECK(program_store::next_run_at_ms(daily, 1767259800000LL, 0) == 1767346200000LL,
          "computes next daily local time after the due minute");

        program_store::ProgramSchedule weekly;
        weekly.trigger = program_store::Trigger::Weekly;
        weekly.local_time = "09:30";
          weekly.weekdays = (1u << 4);  // Sunday is bit 0; the input is Thursday.
          CHECK(program_store::next_run_at_ms(weekly, 1767259800000LL, 0) == 1767864600000LL,
            "computes the next selected weekly local time");
      }

      // 3.14.0：工作日（周一~周五）成为一等触发方式。2026-01-01 是周四，09:30 那一刻已过，
// 下一次必须是周五（同周、不是周一），且周末要跳过。
void test_weekdays_trigger() {
  program_store::ProgramSchedule plan;
  plan.trigger = program_store::Trigger::Weekdays;
  plan.local_time = "09:30";
  // 周四 09:30：严格晚于 now → 周五 09:30（同周，不是下周一）。
  CHECK(program_store::next_run_at_ms(plan, 1767259800000LL, 0) == 1767346200000LL,
        "工作日：周四已过取周五");
  // 周五 09:30 已过 → 下周一 09:30（跳过周末）。
  CHECK(program_store::next_run_at_ms(plan, 1767346200000LL, 0) == 1767605400000LL,
        "工作日：周五已过顺延到下周一");
  CHECK(program_store::next_run_at_ms(plan, 1767605400000LL, 0) == 1767691800000LL,
        "工作日：周一已过取周二");
  // 每天 / 一次性：行为与 3.13.0 一字未改。
  CHECK(wake_repeat::parse(wake_repeat::to_str(wake_repeat::Repeat::Daily)) ==
            wake_repeat::Repeat::Daily,
        "基础设施自检：daily 名称往返");
}

// 每周掩码为空 = 排不出任何到点：必须回 0（调用方据此拒绝创建），不能猜一个默认星期。
void test_empty_weekday_mask_is_invalid() {
  program_store::ProgramSchedule plan;
  plan.trigger = program_store::Trigger::Weekly;
  plan.local_time = "08:00";
  plan.weekdays = 0;
  CHECK(program_store::next_run_at_ms(plan, 1767259800000LL, 0) == 0,
        "每周：没有勾选任何星期时排不出下一次到点");
  plan.local_time = "25:00";
  plan.trigger = program_store::Trigger::Daily;
  CHECK(program_store::next_run_at_ms(plan, 1767259800000LL, 0) == 0,
        "非法时刻排不出下一次到点（不静默当成 00:00）");
}

// 3.14.0 新增字段：剩余次数往返 + 旧配置兼容（缺失即「不限」）。
void test_repeat_remaining_round_trip() {
  program_store::Store store;
  program_store::ProgramSchedule plan;
  plan.id = "p1";
  plan.program_id = "editor";
  plan.operation = program_store::ProgramOperation::Stop;
  plan.trigger = program_store::Trigger::Weekdays;
  plan.local_time = "22:00";
  plan.repeat_remaining = 5;
  plan.enabled = true;
  store.schedules.push_back(plan);

  const auto restored = program_store::from_json(program_store::to_json(store));
  CHECK(restored.schedules.size() == 1 &&
            restored.schedules.front().trigger == program_store::Trigger::Weekdays &&
            restored.schedules.front().repeat_remaining == 5,
        "往返后「工作日 22:00 · 剩余 5 次」一致");
  if (restored.schedules.size() == 1) {
    CHECK(wake_repeat::describe(restored.schedules.front().spec()) ==
              std::string("工作日 22:00 · 剩余 5 次"),
          "往返后能拼出同一句列表描述");
  }

  // 旧配置（没有 repeatRemaining / 新取值）读进来必须是「不限」+ 原有语义。
  const auto legacy = nlohmann::json::parse(
      R"({"version":2,"schedules":[{"id":"old","programId":"editor","operation":"stop",
         "trigger":"daily","localTime":"23:00","weekdays":127,"enabled":true}]})");
  const auto old = program_store::from_json(legacy);
  CHECK(old.schedules.size() == 1 && old.schedules.front().repeat_remaining == 0 &&
            old.schedules.front().trigger == program_store::Trigger::Daily,
        "旧配置的新字段缺失时按「不限」处理");
  const auto bad = nlohmann::json::parse(
      R"({"schedules":[{"id":"b","programId":"editor","operation":"stop","trigger":"daily",
         "localTime":"23:00","repeatRemaining":-4}]})");
  const auto parsed_bad = program_store::from_json(bad);
  CHECK(parsed_bad.schedules.size() == 1 && parsed_bad.schedules.front().repeat_remaining == 0,
        "负数剩余次数按「不限」处理");
}

    void test_settings_node_round_trip() {
      nlohmann::json settings{{"themeMode", "dark"}};
      program_store::Store store;
      store.profiles.push_back(sample_profile());
      program_store::write_settings(settings, store);
      const auto restored = program_store::read_settings(settings);
      CHECK(restored.profiles.size() == 1 && restored.profiles.front().id == "editor",
            "restores program control store from settings node");
      CHECK(settings.value("themeMode", "") == "dark", "preserves unrelated settings keys");
      settings["programControl"]["pipelines"] = nlohmann::json::array({{{"id", "pipeline-1"}}});
      program_store::write_settings(settings, store);
      CHECK(settings["programControl"]["pipelines"].size() == 1,
            "saving program control preserves configured pipelines");
    }

}  // namespace

int main() {
  test_profile_validation();
  test_json_round_trip();
  test_legacy_profile_defaults();
  test_remote_payload_validation();
  test_next_run_calculation();
  test_weekdays_trigger();
  test_empty_weekday_mask_is_invalid();
  test_repeat_remaining_round_trip();
  test_settings_node_round_trip();
  std::error_code cleanup_error;
  std::filesystem::remove(fixture_executable(), cleanup_error);
  if (g_fail == 0) {
    std::printf("\nAll program store tests passed\n");
    return 0;
  }
  std::printf("\n%d program store tests failed\n", g_fail);
  return 1;
}
