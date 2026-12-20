// 雷神本地日志的纯逻辑解析。
// 这部分不依赖 Windows，单独测试可以防止日志格式轻微变化后把「加速成功」误判成
// 「点击了加速」，或者丢掉 game_process 导致游戏退出后永远不停止会话。
#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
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

inline void set_game_id(State& state, const std::string& game_id) {
  if (!game_id.empty()) state.game_id = game_id;
}

}  // namespace detail

class Parser {
 public:
  const State& state() const { return state_; }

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
    state_.game_processes.clear();
    state_.launch_path.clear();
    detail::set_game_id(state_, detail::string_value(payload, "game_id"));
    const std::string game_name = detail::string_value(payload, "game_name");
    if (!game_name.empty()) state_.game_name = game_name;
    state_.line_name = detail::string_value(payload, "show_name");
    state_.status = "starting";
    pending_launch_id_ = state_.game_id;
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
    detail::set_game_id(state_, game_id);
    const std::string game_name = detail::string_value(option, "game_name");
    if (!game_name.empty()) state_.game_name = game_name;
    state_.line_name = detail::string_value(option, "show_name");
    state_.status = detail::string_value(payload, "status");
    const bool was_accelerating = state_.accelerating;
    state_.accelerating = state_.status == "running";
    if (state_.accelerating && !orphan_launch_.empty()) {
      state_.launch_path = orphan_launch_;
      orphan_launch_.clear();
    }
    if (state_.accelerating && !was_accelerating) {
      pending_launch_id_ = state_.game_id;
      return Event::AccelerationRunning;
    }
    if (!state_.accelerating && was_accelerating) return Event::AccelerationStopped;
    return Event::None;
  }

  Event parse_launch(const std::string& line) {
    const auto payload = detail::first_object(detail::json_after(line, "ipc handle launch-local-game"));
    if (!payload.is_object()) return Event::None;
    const std::string game_id = detail::string_value(payload, "game_id", state_.game_id);
    detail::set_game_id(state_, game_id);
    state_.game_processes.clear();
    detail::add_processes(payload.value("game_process", nlohmann::json()), state_.game_processes);
    const std::string launch = detail::string_value(payload, "launch_path");
    if (!launch.empty()) state_.launch_path = launch;
    if (pending_launch_id_.empty() || pending_launch_id_ == state_.game_id) {
      pending_launch_id_ = state_.game_id;
    }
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
  std::string pending_launch_id_;
};

}  // namespace leigod_automation
