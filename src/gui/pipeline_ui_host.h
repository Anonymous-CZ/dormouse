// 流水线的 UI 线程入口：配置载入/持久化、软件边沿与雷神事件触发、结果落地。
//
// 这一层和 pipeline_host（后台执行器）分开：执行器只依赖 Win32 系统模块，
// 可以被 test_pipeline_host 单独链接；这一层依赖 UiState / program_host，只在主程序里用。
#pragma once

#include <string>

#include "gui/pipeline_host.h"
#include "nlohmann/json.hpp"

namespace gui {
struct UiState;
}

namespace gui::pipeline_host {

// UI 线程的配置入口：读入 programControl.pipelines（有旧固定联动时一次性迁移成流水线），
// 首次载入后把旧 automationEnabled 置 false，避免新旧两条链各执行一次。
void init(UiState& st, const nlohmann::json& settings);
bool persist(UiState& st);
// 每拍心跳：做软件进程边沿判定 + 消费雷神成功事件，然后对命中的流水线发起 trigger。
void tick(UiState& st);
// UI 心跳停止后先结束采样线程，不能把未完成采样留到静态对象析构阶段。
void stop_process_probe();
// 手动运行一条已保存流水线（更新 run 状态，返回入队结果）。
TriggerResult trigger_pipeline(UiState& st, const std::string& pipeline_id);
// 消费一条 worker 结果：更新运行摘要，软件启停结果交回 program_host 记账。
void apply_result(UiState& st, const Result& result);

}  // namespace gui::pipeline_host
