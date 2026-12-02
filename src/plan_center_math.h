// 「计划中心」的聚合纯逻辑（不 include <windows.h>，可由 test_plan_center_math 独立链接）。
//
// 背景（3.14.0）：计划原先分成两摊 —— 电源计划（休眠 / 睡眠 / 唤醒）在计划页，
// 软件定时计划（启动 / 停止某个软件）在软件控制页的「关闭规则」区块，两条链路的数据源、
// 调度驱动、存储文件全都不一样（scheduler + plans.json vs program_host + config.toml）。
// 计划中心把两者聚合成一张列表，但**只在视图层聚合**：两条链路的存储与调度一个字都没动。
//
// 这一层只做三件事，全部可单测：
//   1) 把两种真值（scheduler::ScheduleOut / program_store::ProgramSchedule）拍平成同一行；
//   2) 行内取消要按来源分派（电源 → scheduler::cancel_schedule，软件 →
//      program_host::delete_program_schedule），因此每行必须带 Source 与各自的 id；
//   3) 筛选与排序：待执行在前（按到期时间升序，最近的先做）、已结束按创建时间倒序。
//
// 刻意不在这里 include gui/pages.h 或 gui/ui_state.h：那会把整个自绘 GUI 拖进单测，
// 而这一层的全部价值就是「不跑 GUI 也能验证聚合与排序」。
#pragma once

#include <algorithm>
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "program_store.h"
#include "scheduler.h"
#include "timeutil.h"
#include "wake_repeat.h"

namespace plan_center {

// 行的来源。取消 / 删除动作按它分派到不同接口 —— 两边的 id 空间互不相干，
// 只带 id 不带来源必然误删另一条链上的同 id 记录。
enum class Source { Power, Program };

inline const char* source_str(Source source) {
  return source == Source::Program ? "program" : "power";
}

// 电源动作的中文名（与 gui/pages.h 的 action_label 同文案；这一层不能 include 它，
// 但两处必须一致 —— test_plan_center_math 会钉死这组取值）。
inline const char* power_action_label(const std::string& action) {
  if (action == "hibernate") return "休眠";
  if (action == "wake") return "唤醒";
  return "睡眠";
}

// 软件动作的中文名。
inline const char* program_action_label(const std::string& action) {
  return action == "stop" ? "停止" : "启动";
}

struct Row {
  Source source = Source::Power;
  std::string id;       // 来源域内唯一
  std::string action;   // hibernate/sleep/wake/start/stop
  std::string title;    // 「休眠 · 明早」/「启动 微信」
  std::string target;   // 软件计划的软件名（电源计划为空）
  std::string detail;   // 重复描述；一次性为空
  int64_t due_at_ms = 0;
  std::string due_local;
  std::string created_at_local;
  // 排序用的创建时间（电源计划取 created_at_ms，软件计划取 createdAtMs；缺失为 0）。
  int64_t created_at_ms = 0;
  // 状态取值与 gui/pages.h 的 status_chip 同一套：scheduled/armed/fired/cancelled。
  std::string status;
  bool active = false;  // 待执行 / 已布防
  int64_t seconds_remaining = -1;
};

// 聚合。program_name_of 由调用方给（配置表在 UI 线程的 st.programs.store 里）；
// 查不到名字的软件计划仍然列出（标题回退成「启动 未知软件」），**不能**丢掉这一行 ——
// 用户看不到的计划才是删不掉的那条幽灵计划。
inline std::vector<Row> build(
    const std::vector<scheduler::ScheduleOut>& power,
    const std::vector<program_store::ProgramSchedule>& programs,
    const std::function<std::string(const std::string&)>& program_name_of, int64_t now_ms,
    int64_t local_offset_ms) {
  std::vector<Row> rows;
  rows.reserve(power.size() + programs.size());

  for (const auto& s : power) {
    Row row;
    row.source = Source::Power;
    row.id = s.id;
    row.action = s.action;
    row.title = power_action_label(s.action);
    if (!s.label.empty()) row.title += " · " + s.label;
    // 一次性计划的 describe() 是空串：列表里那行就只剩标题，不会多一句废话。
    row.detail = wake_repeat::describe(s.repeat_spec());
    row.due_at_ms = s.due_at_ms;
    row.due_local = s.due_at_local;
    row.created_at_local = s.created_at_local;
    row.created_at_ms = s.created_at_ms;
    row.status = s.status;
    row.active = s.status == "scheduled" || s.status == "armed";
    if (row.active && s.seconds_remaining.has_value()) row.seconds_remaining = *s.seconds_remaining;
    rows.push_back(std::move(row));
  }

  for (const auto& p : programs) {
    Row row;
    row.source = Source::Program;
    row.id = p.id;
    row.action = p.operation == program_store::ProgramOperation::Start ? "start" : "stop";
    const std::string name = program_name_of ? program_name_of(p.program_id) : std::string();
    row.target = name.empty() ? std::string("未知软件") : name;
    row.title = std::string(program_action_label(row.action)) + " " + row.target;
    if (!p.label.empty()) row.title += " · " + p.label;
    row.detail = wake_repeat::describe(p.spec());
    row.due_at_ms = p.next_run_at_ms;
    if (p.next_run_at_ms > 0) {
      row.due_local = timeutil::fmt_local(p.next_run_at_ms, local_offset_ms);
    }
    row.created_at_ms = p.created_at_ms;
    if (p.created_at_ms > 0) {
      row.created_at_local = timeutil::fmt_local(p.created_at_ms, local_offset_ms);
    }
    // 软件计划没有 RTC 布防态，只有「启用中」与「已失效」。判据用 enabled（而不是
    // 「next_run 是否还在未来」）：到点后的那一小段窗口里 next_run 已经过去、而 tick 还没
    // 执行，用它当判据会让这一行在列表里闪一下「已执行」再变回「待执行」。
    row.active = p.enabled && p.next_run_at_ms > 0;
    row.status = row.active ? "scheduled" : (p.last_run_at_ms > 0 ? "fired" : "cancelled");
    if (row.active) {
      const int64_t remaining = (p.next_run_at_ms - now_ms) / 1000;
      row.seconds_remaining = remaining > 0 ? remaining : 0;
    }
    rows.push_back(std::move(row));
  }
  return rows;
}

// 筛选 + 排序。filter_mode：0 = 全部，1 = 待执行，2 = 已结束（与计划页分段器一致）。
// 待执行按到期时间升序（最近的排最前）；已结束按创建时间倒序（最新的排最前）。
inline std::vector<Row> apply_filter_and_sort(std::vector<Row> rows, int filter_mode) {
  std::vector<Row> out;
  out.reserve(rows.size());
  for (auto& row : rows) {
    if (filter_mode == 1 && !row.active) continue;
    if (filter_mode == 2 && row.active) continue;
    out.push_back(std::move(row));
  }
  std::stable_sort(out.begin(), out.end(), [](const Row& a, const Row& b) {
    if (a.active != b.active) return a.active;       // 待执行一律排在已结束之前
    if (a.active) return a.due_at_ms < b.due_at_ms;  // 最近的先做
    return a.created_at_ms > b.created_at_ms;        // 已结束：最新创建的先列
  });
  return out;
}

// 待执行条数（侧栏角标）：两类来源合计。传未筛选的 build() 结果。
inline int active_count(const std::vector<Row>& rows) {
  int count = 0;
  for (const auto& row : rows) {
    if (row.active) ++count;
  }
  return count;
}

}  // namespace plan_center
