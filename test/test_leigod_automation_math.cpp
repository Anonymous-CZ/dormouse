// 防止雷神会话被误判、launch-local-game 的进程名没有保留下来，
// 进而在游戏退出后无法按触发软件匹配并停止当前加速会话（或误停别的游戏）。
#include "leigod_automation_math.h"

#include <chrono>
#include <filesystem>
#include <fstream>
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

  const std::string running1 = R"(notify [accelerating-status-change] {"id":"106","status":"running"})";
  const std::string stopped1 = R"(notify [accelerating-status-change] {"id":"106","status":"normal"})";
  const std::string running2 = R"(notify [accelerating-status-change] {"id":"123","status":"running"})";
  Parser sessions;
  sessions.parse_line(running1);
  auto first = sessions.current_session();
  check(first && first->game_id == "106" && first->session_id != 0,
        "running status starts a uniquely identified session");
  sessions.parse_line(running1);
  auto repeated = sessions.current_session();
  check(repeated && repeated->session_id == first->session_id,
        "duplicate running keeps the same session");
  sessions.parse_line(stopped1);
  sessions.parse_line(running1);
  auto first_again = sessions.current_session();
  check(first_again && first_again->session_id != first->session_id,
        "reacceleration after stop creates another session");
  sessions.parse_line(running2);
  auto second = sessions.current_session();
  check(second && first_again && second->session_id != first_again->session_id &&
            second->game_id == "123",
        "switching games while running creates another session");
  sessions.parse_line(stopped1);
  check(sessions.state().accelerating && sessions.state().game_id == "123",
        "late stopped notification for an old game cannot invalidate a newer one");
  sessions.parse_line(R"(ipc handle launch-local-game with [{"game_id":106,"game_process":"wrong.exe"}])");
  check(sessions.state().game_processes.empty() && sessions.state().game_id == "123",
        "late launch information does not contaminate current session");
  sessions.parse_line(R"(ipc handle start-acc with [{"game_id":123}])");
  check(!sessions.current_session(), "new start invalidates old session even for the same game");
  sessions.parse_line(running2);
  auto third = sessions.current_session();
  check(third && second && third->session_id != second->session_id,
        "same game reacceleration receives a new session id");
  sessions.parse_line(R"(notify [accelerating-status-change] {"id":"123","status":"normal"})");
  check(third && sessions.last_stopped_session_id() == third->session_id,
        "stopped event confirms the specific session identity");
  sessions.parse_line(running2);
  sessions.reset();
  check(!sessions.current_session(), "log source reset invalidates session");
  sessions.parse_line(running2);
  auto fourth = sessions.current_session();
  check(fourth && third && fourth->session_id > third->session_id,
        "log rotation cannot reuse an earlier session id");

  SessionContext pubg{7, "106", {"tslgame.exe", "tslgame_be.exe"}};
  check(session_matches_process(pubg, "TslGame.exe"),
        "session matches game process name case-insensitively");
  check(session_matches_process(pubg, "tslgame_be.exe"),
        "session matches any accelerated game process");
  check(!session_matches_process(pubg, "other.exe"),
        "session does not match a different game");
  check(!session_matches_process(pubg, ""),
        "empty process name never matches a session");
  check(decide_stop_session(std::nullopt, "TslGame.exe") == StopSessionDecision::Skip,
        "no active session skips stop node safely");
  check(decide_stop_session(pubg, "TslGame.exe") == StopSessionDecision::Stop,
        "matching active session is stopped");
  check(decide_stop_session(pubg, "other.exe") == StopSessionDecision::OtherGame,
        "active session for another game is never stopped");
  SessionContext blind{8, "106", {}};
  check(decide_stop_session(blind, "TslGame.exe") == StopSessionDecision::Stop,
        "active session without process list is treated as the target game");
  const std::string payload = stop_all_payload();
  check(payload.find("\"method\":100007") != std::string::npos &&
            payload.find("\"game_id\":-1") != std::string::npos &&
            payload.find("\"_reason\":\"other\"") != std::string::npos,
        "stop payload matches the client stop-all command");
  const std::string pause_payload = time_pause_payload(106);
  check(pause_payload.find("\"method\":100007") != std::string::npos &&
            pause_payload.find("\"game_id\":106") != std::string::npos &&
            pause_payload.find("\"_reason\":\"timePause\"") != std::string::npos &&
            time_pause_payload(0).empty(),
        "pause payload matches the client timePause command");
  check(extract_account_token("x?foo=1&account_token=abc123_-XYZ&bar=2") == "abc123_-XYZ",
        "extracts account token from the last logged request URL");
  check(extract_account_token("account_token=abc123_-\nnext") == "abc123_-",
        "account token extraction stops at non-token characters");
  check(extract_account_token("no token here").empty(),
        "missing account token yields empty");

  namespace fs = std::filesystem;
  // 用当前目录（ctest 的 cwd 是 build/）建临时目录：Windows 的 TEMP 常是 8.3 短路径，
  // 在它下面 CreateDirectory 会得到 ERROR_ACCESS_DENIED（2026-12-23 本机实测）。
  const fs::path log_dir =
      fs::current_path() /
      ("dormouse-leigod-log-test-" +
       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::error_code ec;
  fs::create_directories(log_dir, ec);
  check(!ec, "creates temporary log directory");
  { std::ofstream(log_dir / "main-2026-12-18.log") << "old"; }
  { std::ofstream(log_dir / "main-2026-12-20.log") << "new"; }
  { std::ofstream(log_dir / "debug-2026-12-21.log") << "debug"; }
  { std::ofstream(log_dir / "main-2026-12-21.txt") << "not a log"; }
  const auto old_time = fs::file_time_type::clock::now() - std::chrono::hours(2);
  const auto new_time = fs::file_time_type::clock::now() - std::chrono::minutes(1);
  fs::last_write_time(log_dir / "main-2026-12-18.log", old_time, ec);
  fs::last_write_time(log_dir / "main-2026-12-20.log", new_time, ec);
  fs::last_write_time(log_dir / "debug-2026-12-21.log",
                      fs::file_time_type::clock::now(), ec);
  check(is_main_log_file(log_dir / "main-2026-12-18.log"),
        "recognizes main log filename");
  check(!is_main_log_file(log_dir / "debug-2026-12-21.log") &&
            !is_main_log_file(log_dir / "main-2026-12-21.txt"),
        "ignores non-main-log files");
  check(latest_main_log_in(log_dir).filename() == L"main-2026-12-20.log",
        "picks the most recently written main log even when not named today");
  check(latest_main_log_in(log_dir / "missing").empty(),
        "missing log directory yields no log path");
  fs::remove_all(log_dir, ec);

  ExitObservation exit;
  check(!exit.observe(false, 0, 5000) && !exit.observe(false, 10000, 5000),
        "absence before a game appears must never count as exit");
  check(!exit.observe(true, 12000, 5000) && !exit.observe(false, 13000, 5000),
        "after appearance wait through launcher transitions");
  check(!exit.observe(std::nullopt, 18000, 5000), "enumeration failure does not prove exit");
  check(!exit.observe(false, 19000, 5000) && exit.observe(false, 24000, 5000),
        "confirmed continuous absence after appearance counts as exit");
  return failures == 0 ? 0 : 1;
}
