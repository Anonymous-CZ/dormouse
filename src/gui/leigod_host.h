// 雷神本地联动后台线程。
//
// 「暂停雷神时长」只调用账号暂停接口，不操作客户端窗口或结束加速。
// 免费加速可继续运行，客户端界面未刷新、没有会话停止事件均不能判为暂停失败。
// 旧 StopLeigod 节点按同一动作执行，配置加载/保存时统一为 PauseLeigod。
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
