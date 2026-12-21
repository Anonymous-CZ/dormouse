// 雷神本地联动后台线程。
//
// 监视线程只增量读取日志并维护当前加速会话；「停止雷神加速」节点在软件启动/退出
// 流程中按触发软件匹配当前会话，再通过 SDK 本地 WebSocket 停止本次加速。
#pragma once

#include <optional>

#include "gui/pipeline_host.h"
#include "leigod_automation_math.h"

namespace gui::leigod_host {

using SessionContext = leigod_automation::SessionContext;

// 启动 / 停止雷神联动监视器。没有雷神客户端时线程只做低频探测，不影响其它功能。
void start();
void stop();

// 配置按值捕获，后台执行。WaitGameExit 按触发软件进程等待退出；
// StopLeigod / PauseLeigod 在执行时读取当前加速会话并按触发软件进程匹配。
pipeline_host::LeigodAdapter make_adapter(std::string trigger_program_id);

}  // namespace gui::leigod_host
