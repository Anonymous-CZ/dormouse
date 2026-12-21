// 雷神本地日志的纯逻辑解析。
// 这部分不依赖 Windows，单独测试可以防止日志格式轻微变化后把「加速成功」误判成
// 「点击了加速」，或者丢掉 game_process 导致游戏退出后永远不停止会话。
#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "nlohmann/json.hpp"

namespace leigod_automation {

enum class Event {
  None,
  AccelerationRunning,
  AccelerationStopped,
  LaunchInfoUpdated,
};

struct State {
  bool accelerating = false;
  std::string status;
  std::string game_id;
  std::string game_name;
  std::string line_name;
  std::vector<std::string> game_processes;
  std::string launch_path;
  uint64_t session_id = 0;
};

struct SessionContext {
  uint64_t session_id = 0;
  std::string game_id;
  std::vector<std::string> game_processes;
};

inline bool same_session(const SessionContext& a, const SessionContext& b) {
  return a.session_id != 0 && a.session_id == b.session_id && a.game_id == b.game_id;
}

// 只有真实观察到目标进程运行过，随后持续不存在，才允许执行后续关闭加速节点。
class ExitObservation {
 public:
  bool observe(std::optional<bool> alive, uint64_t now, uint64_t grace_ms) {
    if (!alive || *alive) {
      if (alive && *alive) seen_ = true;
      missing_since_.reset();
      return false;
    }
    if (!seen_) return false;
    if (!missing_since_) missing_since_ = now;
    return now - *missing_since_ >= grace_ms;
  }

 private:
  bool seen_ = false;
  std::optional<uint64_t> missing_since_;
};

namespace detail {

inline nlohmann::json json_after(const std::string& line, const char* marker) {
  const size_t marker_pos = line.find(marker);
  if (marker_pos == std::string::npos) return nullptr;
  const size_t tail_pos = marker_pos + std::char_traits<char>::length(marker);
  const std::string tail = line.substr(tail_pos);
  const size_t object_pos = tail.find('{');
  const size_t array_pos = tail.find('[');
  size_t start = std::string::npos;
  if (object_pos != std::string::npos) start = object_pos;
  if (array_pos != std::string::npos) start = std::min(start, array_pos);
  if (start == std::string::npos) return nullptr;
  return nlohmann::json::parse(tail.substr(start), nullptr, false);
}

inline nlohmann::json first_object(const nlohmann::json& value) {
  if (value.is_object()) return value;
  if (!value.is_array()) return nullptr;
  for (const auto& item : value) {
    if (item.is_object()) return item;
  }
  return nullptr;
}

inline std::string lower(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return value;
}

inline std::string string_value(const nlohmann::json& object, const char* key,
                                const std::string& fallback = {}) {
  if (!object.is_object()) return fallback;
  const auto it = object.find(key);
  if (it == object.end()) return fallback;
  if (it->is_string()) return it->get<std::string>();
  if (it->is_number_integer()) return std::to_string(it->get<int64_t>());
  if (it->is_number_unsigned()) return std::to_string(it->get<uint64_t>());
  return fallback;
}

inline void add_processes(const nlohmann::json& value, std::vector<std::string>& output) {
  if (value.is_string()) {
    std::string text = value.get<std::string>();
    size_t start = 0;
    for (;;) {
      const size_t comma = text.find(',', start);
      std::string item = text.substr(start, comma == std::string::npos ? std::string::npos
                                                                        : comma - start);
      const auto first = item.find_first_not_of(" \t\r\n");
      const auto last = item.find_last_not_of(" \t\r\n");
      if (first != std::string::npos) {
        item = item.substr(first, last - first + 1);
        if (!item.empty()) output.push_back(lower(item));
      }
      if (comma == std::string::npos) break;
      start = comma + 1;
    }
    return;
  }
  if (!value.is_array()) return;
  for (const auto& item : value) {
    if (item.is_string()) add_processes(item, output);
  }
}

}  // namespace detail

// 「停止雷神加速」按触发软件匹配当前加速会话：雷神日志里的进程名已转小写，
// 软件配置里可能是任意大小写，比较前统一转小写；空进程名不匹配任何会话，
// 避免用户没填进程名时误停别的游戏。
inline bool session_matches_process(const SessionContext& session,
                                    const std::string& process_name) {
  const std::string expected = detail::lower(process_name);
  if (expected.empty()) return false;
  for (const auto& process : session.game_processes) {
    if (detail::lower(process) == expected) return true;
  }
  return false;
}

enum class StopSessionDecision { Skip, Stop, OtherGame };

// 「停止雷神加速」的决策：没有当前加速会话（已停止或从未开始）时安全跳过，
// 让后续音量/亮度节点继续执行；有会话但不是目标软件时拒绝，避免误停别的游戏。
// 雷神在游戏已经运行后手动点「开始加速」时，日志里可能没有 launch-local-game
// 的 game_process 列表；此时无法按进程名核对，按当前唯一加速会话处理。
inline StopSessionDecision decide_stop_session(const std::optional<SessionContext>& active,
                                               const std::string& process_name) {
  if (!active) return StopSessionDecision::Skip;
  if (active->game_processes.empty()) return StopSessionDecision::Stop;
  return session_matches_process(*active, process_name) ? StopSessionDecision::Stop
                                                        : StopSessionDecision::OtherGame;
}

// 客户端「停止加速」按钮同款本地 SDK 报文：game_id=-1 表示停止全部加速。
// 不要改成当前会话的 game_id 再配 "_reason":"other"：SDK 会回 code 200 却不结束会话
// （2026-12-21 实机日志已复现），最终必须以主日志的 normal 事件确认停止。
inline const char* stop_all_payload() {
  return R"({"method":100007,"param":{"game_id":-1,"_reason":"other","reason":{"code":555,"message":"other"}},"id":1})";
}

// 客户端「暂停时长」按钮结束当前加速会话的 100007 报文（game_id 为当前会话）。
inline std::string time_pause_payload(int game_id) {
  if (game_id <= 0) return {};
  return std::string(R"({"method":100007,"param":{"game_id":)") + std::to_string(game_id) +
         R"(,"_reason":"timePause","reason":{"code":555,"message":"timePause"}},"id":1})";
}

inline bool is_log_file_with_prefix(const std::filesystem::path& path,
                                    const std::wstring& prefix) {
  const std::wstring name = path.filename().wstring();
  return name.size() > prefix.size() + 4 &&
         name.compare(0, prefix.size(), prefix) == 0 &&
         name.compare(name.size() - 4, 4, L".log") == 0;
}

inline bool is_main_log_file(const std::filesystem::path& path) {
  return is_log_file_with_prefix(path, L"main-");
}

inline bool is_http_log_file(const std::filesystem::path& path) {
  return is_log_file_with_prefix(path, L"http-");
}

inline std::filesystem::path latest_log_in(const std::filesystem::path& directory,
                                           const std::wstring& prefix) {
  std::error_code error;
  std::filesystem::path best;
  std::filesystem::file_time_type best_time{};
  bool found = false;
  for (std::filesystem::directory_iterator it(directory, error), end;
       !error && it != end; it.increment(error)) {
    std::error_code file_error;
    if (!it->is_regular_file(file_error) || file_error) continue;
    if (!is_log_file_with_prefix(it->path(), prefix)) continue;
    const auto modified = it->last_write_time(file_error);
    if (file_error) continue;
    if (!found || modified > best_time) {
      best = it->path();
      best_time = modified;
      found = true;
    }
  }
  return best;
}

// 雷神主日志按客户端本次运行开始的那天命名（如 main-2026-12-18.log），
// 并不是每天都会新建：客户端连续开几天时，今天的日期反而没有文件。
// 取目录里最近写入的 main-*.log，避免只找“今天”的文件导致会话状态永远为空。
inline std::filesystem::path latest_main_log_in(const std::filesystem::path& directory) {
  return latest_log_in(directory, L"main-");
}

// 账号登录令牌出现在客户端 http-*.log 的请求 URL 里；暂停时长接口需要它。
inline std::filesystem::path latest_http_log_in(const std::filesystem::path& directory) {
  return latest_log_in(directory, L"http-");
}

inline std::string extract_account_token(const std::string& text) {
  static const std::string marker = "account_token=";
  const size_t pos = text.rfind(marker);
  if (pos == std::string::npos) return {};
  const size_t begin = pos + marker.size();
  size_t end = begin;
  while (end < text.size()) {
    const unsigned char c = static_cast<unsigned char>(text[end]);
    if (!(std::isalnum(c) || c == '_' || c == '-')) break;
    ++end;
  }
  if (end == begin || end - begin > 128) return {};
  return text.substr(begin, end - begin);
}

class Parser {
 public:
  explicit Parser(uint64_t generation = 0) : generation_(generation) {}
  const State& state() const { return state_; }
  uint64_t generation() const { return generation_; }
  uint64_t last_stopped_session_id() const { return last_stopped_session_id_; }

  std::optional<SessionContext> current_session() const {
    if (!state_.accelerating || state_.session_id == 0) return std::nullopt;
    return SessionContext{state_.session_id, state_.game_id, state_.game_processes};
  }

  void reset() {
    state_ = {};
    orphan_launch_.clear();
  }

  Event parse_line(const std::string& line) {
    if (line.find("accelerating-status-change") != std::string::npos) {
      return parse_status(line);
    }
    if (line.find("ipc handle start-acc") != std::string::npos) {
      return parse_start(line);
    }
    if (line.find("ipc handle launch-local-game") != std::string::npos) {
      return parse_launch(line);
    }
    if (line.find("sdk-signal") != std::string::npos) {
      return parse_sdk_signal(line);
    }
    return Event::None;
  }

 private:
  Event parse_start(const std::string& line) {
    const auto payload = detail::first_object(detail::json_after(line, "ipc handle start-acc"));
    if (!payload.is_object()) return Event::None;
    const std::string game_id = detail::string_value(payload, "game_id");
    if (game_id.empty()) return Event::None;
    state_ = {};
    state_.game_id = game_id;
    state_.game_name = detail::string_value(payload, "game_name");
    state_.line_name = detail::string_value(payload, "show_name");
    state_.status = "starting";
    if (!orphan_launch_.empty()) {
      state_.launch_path = orphan_launch_;
      orphan_launch_.clear();
    }
    state_.accelerating = false;
    return Event::None;
  }

  Event parse_status(const std::string& line) {
    const auto payload = detail::first_object(detail::json_after(line, "accelerating-status-change"));
    if (!payload.is_object()) return Event::None;
    const auto option_it = payload.find("option");
    const auto option = option_it != payload.end() && option_it->is_object()
                            ? *option_it
                            : nlohmann::json::object();
    const std::string game_id = detail::string_value(
        payload, "id", detail::string_value(option, "game_id"));
    const std::string status = detail::string_value(payload, "status");
    if (game_id.empty() || status.empty()) return Event::None;
    if (game_id != state_.game_id) {
      // 旧会话的 normal 通知可能在新会话的 running 之后才写入日志。
      if (status != "running") return Event::None;
      state_ = {};
      state_.game_id = game_id;
    }
    const std::string game_name = detail::string_value(option, "game_name");
    if (!game_name.empty()) state_.game_name = game_name;
    state_.line_name = detail::string_value(option, "show_name");
    state_.status = status;
    const bool was_accelerating = state_.accelerating;
    state_.accelerating = state_.status == "running";
    if (state_.accelerating && !orphan_launch_.empty()) {
      state_.launch_path = orphan_launch_;
      orphan_launch_.clear();
    }
    if (state_.accelerating && !was_accelerating) {
      state_.session_id = ++generation_;
      return Event::AccelerationRunning;
    }
    if (state_.status == "normal" && state_.session_id != 0) {
      last_stopped_session_id_ = state_.session_id;
    }
    if (!state_.accelerating && was_accelerating) return Event::AccelerationStopped;
    return Event::None;
  }

  Event parse_launch(const std::string& line) {
    const auto payload = detail::first_object(detail::json_after(line, "ipc handle launch-local-game"));
    if (!payload.is_object()) return Event::None;
    const std::string game_id = detail::string_value(payload, "game_id", state_.game_id);
    if (game_id.empty() || game_id != state_.game_id) return Event::None;
    state_.game_processes.clear();
    detail::add_processes(payload.value("game_process", nlohmann::json()), state_.game_processes);
    const std::string launch = detail::string_value(payload, "launch_path");
    if (!launch.empty()) state_.launch_path = launch;
    return (!state_.game_processes.empty() || !state_.launch_path.empty())
               ? Event::LaunchInfoUpdated
               : Event::None;
  }

  Event parse_sdk_signal(const std::string& line) {
    const auto payload = detail::first_object(detail::json_after(line, "sdk-signal"));
    if (!payload.is_object()) return Event::None;
    std::string launch;
    static const char* const keys[] = {"steam",  "epic",   "wegame", "tencent",
                                       "xbox",   "ea",     "ubisoft", "battle"};
    for (const char* wanted : keys) {
      for (auto it = payload.begin(); it != payload.end(); ++it) {
        if (detail::lower(it.key()) == wanted && it.value().is_string() &&
            !it.value().get<std::string>().empty()) {
          launch = it.value().get<std::string>();
          break;
        }
      }
      if (!launch.empty()) break;
    }
    if (launch.empty()) {
      for (auto it = payload.begin(); it != payload.end(); ++it) {
        if (!it.value().is_string()) continue;
        const std::string candidate = it.value().get<std::string>();
        if (candidate.find("://") != std::string::npos ||
            detail::lower(candidate).find(".exe") != std::string::npos) {
          launch = candidate;
          break;
        }
      }
    }
    if (launch.empty()) return Event::None;
    if (state_.game_id.empty() || !state_.accelerating) {
      orphan_launch_ = launch;
      return Event::None;
    }
    state_.launch_path = launch;
    return Event::LaunchInfoUpdated;
  }

  State state_;
  std::string orphan_launch_;
  uint64_t generation_ = 0;
  uint64_t last_stopped_session_id_ = 0;
};

}  // namespace leigod_automation
