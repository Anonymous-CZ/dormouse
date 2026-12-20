// 雷神本地联动后台线程。
//
// 工作线程增量读取雷神客户端日志，只有看到 accelerating-status-change 的 running 状态
// 才启动游戏。游戏进程实际退出后，线程再通过雷神 SDK 的本地 WebSocket 发送当前 game_id
// 的停止命令。日志读取、进程枚举和 WebSocket 都不进入 UI 心跳。
#pragma once

#include <string>
#include <vector>

namespace gui::leigod_host {

struct FallbackProfile {
  std::wstring executable_path;
  std::wstring arguments;
  std::wstring working_directory;
  std::string process_name;
  std::string trigger;
  bool stop_leigod = false;
};

// 启动 / 停止雷神联动监视器。没有雷神客户端时线程只做低频探测，不影响其它功能。
void start();
void stop();

// 同步已启用的游戏联动配置，供没有 launch_path 的雷神日志使用。
// 调用方可以在 UI 线程更新，函数只复制数据，不执行系统调用。
void set_fallback_profiles(std::vector<FallbackProfile> profiles);

}  // namespace gui::leigod_host
