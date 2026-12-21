// 雷神本地联动后台线程。
//
// 监视线程只增量读取日志并提供会话事件，专用流水线节点在其执行线程启动授权游戏、
// 等待游戏退出或通过 SDK 本地 WebSocket 停止本次加速。UI 心跳只消费值对象。
#pragma once

#include <optional>

#include "gui/pipeline_host.h"
#include "leigod_automation_math.h"

namespace gui::leigod_host {

using SessionContext = leigod_automation::SessionContext;

// 启动 / 停止雷神联动监视器。没有雷神客户端时线程只做低频探测，不影响其它功能。
void start();
void stop();

// 消费一次仍有效的实时 running 事件。进程元数据可能随后补充，读取 current_session
// 时须再验证 session_id/game_id。历史日志仅建立初始状态，不触发流水线。
std::optional<SessionContext> take_acceleration_success();
std::optional<SessionContext> current_session();
bool is_current_session(const SessionContext& session);

// 配置和会话按值捕获，后台执行；普通进程流水线传 nullopt，只支持 WaitGameExit。
pipeline_host::LeigodAdapter make_adapter(std::optional<SessionContext> session,
                                          std::string trigger_program_id);

}  // namespace gui::leigod_host
