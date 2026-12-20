// 防止雷神 start-acc 被误判成加速成功，或 launch-local-game 的进程名没有保留下来，
// 进而在游戏退出后无法停止当前加速会话。
#include "leigod_automation_math.h"

#include <iostream>

namespace {
int failures = 0;

void check(bool value, const char* name) {
  if (!value) {
    ++failures;
    std::cerr << "FAIL: " << name << '\n';
  }
}
}  // namespace

int main() {
  using namespace leigod_automation;

  Parser parser;
  check(parser.parse_line(
            R"([28572][2026-12-01 13:46:08.501] [info] ipc handle start-acc with [{"game_id":106,"game_name":"PUBG"}])") ==
            Event::None,
        "start acc is not success");
  check(parser.state().game_id == "106" && parser.state().game_name == "PUBG" &&
            !parser.state().accelerating,
        "start acc stores game identity only");

  check(parser.parse_line(
            R"([28572][2026-12-01 13:46:11.804] [debug] notify [accelerating-status-change] {"id":"106","status":"running","option":{"game_name":"PUBG","show_name":"PUBG"}})") ==
            Event::AccelerationRunning,
        "running status is success edge");
  check(parser.state().accelerating && parser.state().status == "running",
        "running status updates state");
  check(parser.parse_line(
            R"([28572][2026-12-01 13:46:12.804] [debug] notify [accelerating-status-change] {"id":"106","status":"running"})") ==
            Event::None,
        "duplicate running status is quiet");

  check(parser.parse_line(
            R"([28572][2026-12-01 13:46:13.804] [info] ipc handle launch-local-game with [{"game_id":106,"game_process":"TslGame.exe,  TslGame_BE.exe","launch_path":"steam://rungameid/578080"}])") ==
            Event::LaunchInfoUpdated,
        "launch info is recognized");
  check(parser.state().launch_path == "steam://rungameid/578080" &&
            parser.state().game_processes.size() == 2 &&
            parser.state().game_processes[0] == "tslgame.exe" &&
            parser.state().game_processes[1] == "tslgame_be.exe",
        "launch info keeps normalized processes");

  check(parser.parse_line(
            R"([28572][2026-12-01 14:00:00.000] [debug] notify [accelerating-status-change] {"id":"106","status":"normal"})") ==
            Event::AccelerationStopped,
        "stopped status is edge");
  check(!parser.state().accelerating, "stopped status clears acceleration");

  Parser early_signal;
  check(early_signal.parse_line(
            R"([28572][2026-12-01 13:46:07.000] [debug] sdk-signal {"Steam":"steam://rungameid/123"})") ==
            Event::None,
        "early sdk signal waits for game identity");
  early_signal.parse_line(
      R"([28572][2026-12-01 13:46:08.000] [info] ipc handle start-acc with [{"game_id":123,"game_name":"Demo"}])");
  early_signal.parse_line(
      R"([28572][2026-12-01 13:46:11.000] [debug] notify [accelerating-status-change] {"id":"123","status":"running"})");
  check(early_signal.state().launch_path == "steam://rungameid/123",
        "early sdk signal is attached after running");

  check(parser.parse_line("unrelated line without a JSON payload") == Event::None,
        "unrelated lines are ignored");
  return failures == 0 ? 0 : 1;
}
