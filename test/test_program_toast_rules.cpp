#include <cstdio>
#include <string>

#include "gui/program_toast_rules.h"

namespace {

int g_fail = 0;

#define CHECK(condition, name)                                               \
  do {                                                                       \
    if (condition) {                                                         \
      std::printf("[PASS] %s\n", name);                                    \
    } else {                                                                 \
      std::printf("[FAIL] %s\n", name);                                    \
      ++g_fail;                                                              \
    }                                                                        \
  } while (0)

bool text_is(const gui::ProgramToast& toast, const char* expected) {
  return std::string(toast.text) == expected;
}

void test_graceful_close_reports_closed() {
  const auto toast = gui::program_stop_toast("ok", "graceful");
  CHECK(text_is(toast, "软件已关闭"), "graceful close says the software is closed");
  CHECK(toast.tone == gui::Tone::Success, "graceful close is a success tone");
}

// 回归本体：超时（已发 WM_CLOSE 但进程仍在）绝不能播报成「软件已关闭」。
void test_timed_out_never_reports_closed() {
  const auto toast = gui::program_stop_toast("ok", "timed_out");
  CHECK(!text_is(toast, "软件已关闭"), "timed out close is not reported as closed");
  CHECK(toast.tone != gui::Tone::Success, "timed out close is not a success tone");
  CHECK(toast.tone == gui::Tone::Caution, "timed out close warns instead");
}

// 强制结束是「进程被强杀」，应用可能丢未保存数据：文案与色调都不能当成平静的成功。
void test_forced_close_is_reported_as_caution() {
  const auto toast = gui::program_stop_toast("ok", "forced");
  CHECK(toast.tone == gui::Tone::Caution, "forced close is a caution tone");
  CHECK(!text_is(toast, "软件已关闭"), "forced close is not reported as a clean close");
}

// 中断（退出路径放弃等待）同样不能报成功。
void test_aborted_close_is_not_reported_as_success() {
  const auto toast = gui::program_stop_toast("ok", "aborted");
  CHECK(toast.tone == gui::Tone::Caution, "aborted close is a caution tone");
  CHECK(!text_is(toast, "软件已关闭"), "aborted close is not reported as closed");
}

void test_no_running_instance_is_caution() {
  const auto toast = gui::program_stop_toast("not_found", "none");
  CHECK(text_is(toast, "没有正在运行的实例"), "missing target says nothing is running");
  CHECK(toast.tone == gui::Tone::Caution, "missing target is a caution tone");
}

void test_unauthorized_program_is_danger() {
  CHECK(gui::program_stop_toast("program_not_authorized", "none").tone == gui::Tone::Danger,
        "stop on a disabled profile is a danger tone");
  CHECK(gui::program_start_toast("program_not_authorized").tone == gui::Tone::Danger,
        "start on a disabled profile is a danger tone");
}

// 未知 mode 不能落进成功分支：将来新增停止分类时漏配文案必须是可见的失败，
// 而不是又一次「假成功」。
void test_unknown_stop_mode_is_danger() {
  CHECK(gui::program_stop_toast("ok", "some_future_mode").tone == gui::Tone::Danger,
        "unknown stop mode is a danger tone");
}

void test_start_toast_mapping() {
  CHECK(text_is(gui::program_start_toast("ok"), "软件已启动"), "started says started");
  CHECK(gui::program_start_toast("ok").tone == gui::Tone::Success,
        "started is a success tone");
  CHECK(text_is(gui::program_start_toast("launch_failed"), "软件启动失败"),
        "launch failure says launch failed");
  CHECK(gui::program_start_toast("launch_failed").tone == gui::Tone::Danger,
        "launch failure is a danger tone");
}

}  // namespace

int main() {
  test_graceful_close_reports_closed();
  test_timed_out_never_reports_closed();
  test_forced_close_is_reported_as_caution();
  test_aborted_close_is_not_reported_as_success();
  test_no_running_instance_is_caution();
  test_unauthorized_program_is_danger();
  test_unknown_stop_mode_is_danger();
  test_start_toast_mapping();
  if (g_fail == 0) {
    std::printf("\nAll program toast rules tests passed\n");
    return 0;
  }
  std::printf("\n%d program toast rules tests failed\n", g_fail);
  return 1;
}
