// 已授权软件托管：配置读取、进程启停、到期调度、心跳摘要、落盘。
//
// 线程模型：
//  - 启停/调度只发生在 UI 线程；软件控制页的启动/关闭按钮例外 —— 它们经
//    gui/program_runner 的工作线程执行（`program_control::stop` 最长等 30s、
//    提权启动要等 UAC），结果经 kMsgProgramResult 回投后由 apply_runner_result 落地；
//  - 云端线程只在心跳里调 program_control_summary() 读容器；
//  - 因此锁只需保护「读改容器」这一小段。原先整段启停都持锁，elevate 启动
//    可能弹 UAC、优雅关闭最多等 30 秒，期间云端心跳与 UI 全部被卡住。
#pragma once

#include <string>
#include <vector>

#include "gui/program_runner.h"
#include "gui/ui_state.h"
#include "nlohmann/json.hpp"

namespace gui::program_host {

enum class PowerAction { Hibernate, Sleep };

// 启动时从 config.toml 读入 store，补算 next_run_at_ms 并刷新 profile_count。
void init(UiState& st, const nlohmann::json& settings);

// 软件配置数（设置页展示，无锁）。
int profile_count(const UiState& st);

// 启动软件，执行后立即落盘。**同步**接口：云端指令 / 定时规则走它。
// 软件控制页的按钮不走这里（见下方 request_start），否则 UAC 期间窗口会卡死。
nlohmann::json start_authorized_program(UiState& st, const std::string& program_id);

// 停止软件，执行后立即落盘。**同步**接口：云端指令 / 定时规则 / 电源动作前关闭走它。
nlohmann::json stop_authorized_program(UiState& st, const std::string& program_id);

nlohmann::json create_program_profile(UiState& st, program_store::ProgramProfile profile);
nlohmann::json update_program_profile(UiState& st, program_store::ProgramProfile profile);
nlohmann::json delete_program_profile(UiState& st, const std::string& program_id);
nlohmann::json toggle_program_profile(UiState& st, const std::string& program_id);

nlohmann::json close_before_power_action(UiState& st, PowerAction action);

// 新建 / 覆盖一条软件计划的入参。3.14.0 起「计划中心」与远程 program_schedule_upsert
// 共用同一条落库路径（授权校验、下次到点计算、落盘只做一次）。
struct ScheduleInput {
  std::string schedule_id;  // 空 = 本地新建（program-plan-<epoch ms>）；非空 = 覆盖同 id 的那条
  std::string program_id;
  program_store::ProgramOperation operation = program_store::ProgramOperation::Start;
  program_store::Trigger trigger = program_store::Trigger::Once;
  int64_t once_at_ms = 0;      // trigger == Once 时生效（绝对时刻）
  std::string local_time;      // 其余模式："HH:MM"
  uint8_t weekdays = 0;        // 仅 Weekly 生效（Weekdays 由客户端按固定掩码展开）
  int repeat_remaining = 0;    // 0 = 不限；n>0 = 还会触发 n 次（含已排定未触发的这次）
  bool enabled = true;
  std::string label;
};

// 创建 / 覆盖软件计划。返回与云端回执同构的 JSON：
//   status = ok / program_not_authorized / invalid_schedule
//   ok 时还带 program_id 与 schedule_id。
// 注意：invalid_schedule 包含「排不出下一次到点」的全部情形（时刻非法、每周没勾星期、
// 到点已过去），调用方（远程指令）据此回 invalid_payload。
nlohmann::json add_program_schedule(UiState& st, const ScheduleInput& input);
nlohmann::json delete_program_schedule(UiState& st, const std::string& schedule_id);

// 软件计划集合的修订号：任何增删改 / 到期推进都自增。供计划中心 O(1) 判断
// 「聚合结果要不要重建」（与 scheduler::revision() 同一思路）。
uint64_t schedule_revision(const UiState& st);
void mark_schedules_changed(UiState& st);

// 到期软件计划：逐条执行，整批结束后只落盘一次。
// 原先每条到期计划内部各落盘一次（读文件 + JSON 解析 + dump + 写文件），
// 同一拍多条到期时磁盘 IO 翻 N 倍。
void run_due_program_schedules(UiState& st);
// 心跳用摘要（is_alive 系统调用在锁外逐个执行）。
nlohmann::json program_control_summary(UiState& st);

// 落盘 programControl 段（load → merge → save）。
void persist(UiState& st);

// ── 软件控制页的异步启停（经 program_runner 工作线程执行）──
// 受理结果：调用方据此决定播报与回退。
enum class AsyncAccept {
  Queued,             // 已入队：稍后经 kMsgProgramResult 回投结果，页面显示「启动中 / 关闭中」
  NotAuthorized,      // 配置不存在或已停用（对应同步接口的 program_not_authorized）
  RunnerUnavailable,  // 执行器未启动（离屏截图等路径）：调用方回退同步接口
};

// UI 线程调用：锁内取配置（停止还需托管实例）快照后入队，立即返回。
AsyncAccept request_start(UiState& st, const std::string& program_id);
AsyncAccept request_stop(UiState& st, const std::string& program_id);

// UI 线程消费一条工作线程结果：清理在途标记、按需落 launches、落盘，
// 并把结果翻译成与同步接口一致的 status / message 供调用方播报。
struct AsyncOutcome {
  bool is_start = false;
  std::string program_id;
  std::string status;  // ok / launch_failed / not_found
  std::string message;
  // 停止结果分类（graceful / forced / timed_out / aborted / none），与同步接口
  // 回执里的 mode 字段同源，可直接喂给 program_stop_toast。
  std::string mode;
};
AsyncOutcome apply_runner_result(UiState& st, const program_runner::Result& result);
// 流水线的启停结果共用托管实例记账，但不清理软件控制页的独立在途请求。
AsyncOutcome apply_pipeline_result(UiState& st, const program_runner::Result& result);

// 兜底：解除超时未返回的在途标记，返回被解除的数量（正常路径不会命中）。
int expire_pending(UiState& st);

}  // namespace gui::program_host
