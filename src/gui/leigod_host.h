// 雷神本地联动适配器。
//
// 「暂停雷神时长」只调用账号暂停接口，不操作客户端窗口或结束加速。
// 免费加速可继续运行，客户端界面未刷新、没有会话停止事件均不能判为暂停失败。
// 旧 StopLeigod 节点按同一动作执行，配置加载/保存时统一为 PauseLeigod。
//
// 3.40.10：不再常驻起日志 watcher 线程。旧线程每 500ms 全量枚举进程找 leigod.exe，
// 读到的会话状态没有任何消费者（暂停接口只在执行时现读安装目录与登录令牌），
// 却是持续 CPU 的固定开销。需要时由 make_adapter 的动作自己查。
#pragma once

#include "gui/pipeline_host.h"
#include "leigod_automation_math.h"

namespace gui::leigod_host {

// 配置按值捕获，后台执行。WaitGameExit 按触发软件进程等待退出；
// StopLeigod / PauseLeigod 在执行时读取客户端安装目录与最新登录令牌。
pipeline_host::LeigodAdapter make_adapter(std::string trigger_program_id);

}  // namespace gui::leigod_host
