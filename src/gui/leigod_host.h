// 雷神本地联动后台线程。
//
// 工作线程增量读取雷神客户端日志，只有看到 accelerating-status-change 的 running 状态
// 才启动游戏。游戏进程实际退出后，线程再通过雷神 SDK 的本地 WebSocket 发送当前 game_id
// 的停止命令。日志读取、进程枚举和 WebSocket 都不进入 UI 心跳。
#pragma once

namespace gui::leigod_host {

// 启动 / 停止雷神联动监视器。没有雷神客户端时线程只做低频探测，不影响其它功能。
void start();
void stop();

}  // namespace gui::leigod_host
