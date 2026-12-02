// 定时亮度计划宿主实现（线程模型与设计理由见 bright_schedule_host.h）。
#include "gui/bright_schedule_host.h"

#include <algorithm>
#include <exception>
#include <string>
#include <utility>
#include <vector>

#include "bright_schedule_store.h"
#include "clock_hm.h"
#include "config_store.h"
#include "gui/display_host.h"
#include "gui/runtime.h"
#include "nlohmann/json.hpp"
#include "power.h"
#include "timeutil.h"
#include "wake_repeat.h"

namespace gui::bright_schedule_host {

namespace {

// 落盘防抖：与 plan_host / settings_host 同一量级 —— 用户连改几条只写一次文件。
constexpr int64_t kDebounceMs = 2000;
// 写失败后的重试间隔：磁盘满 / 权限被拒时 2s 一次打盘会拖慢 UI，5s 足够在问题解决后恢复。
constexpr int64_t kRetryMs = 5000;

std::wstring store_path() {
  return config_store::data_file_path(L"brightness-schedules.json");
}

// 列表行里的「下次执行」：只到分钟。用 fmt_local 再截断而不是自己拼年月日 ——
// 时间格式化必须有唯一真源（timeutil），否则跨时区 / 跨夏令时那天会出现两套结果。
std::string short_local(int64_t epoch_ms, int64_t offset_ms) {
  const std::string full = timeutil::fmt_local(epoch_ms, offset_ms);  // "YYYY-MM-DD HH:MM:SS"
  if (full.size() < 16) return full;
  return full.substr(5, 11);  // "MM-DD HH:MM"
}

// 严格解析 0~100 的整数：不用 atoi/strtol —— 它们对 "50abc" 会返回 50，
// 用户敲错一个字符却得到一条看似正常的计划，比直接报错更难发现。
bool parse_percent(const std::string& text, int& out) {
  const size_t begin = text.find_first_not_of(" \t\r\n");
  if (begin == std::string::npos) return false;
  const size_t end = text.find_last_not_of(" \t\r\n");
  int value = 0;
  for (size_t i = begin; i <= end; ++i) {
    const char c = text[i];
    if (c < '0' || c > '9') return false;
    value = value * 10 + (c - '0');
    if (value > 100) return false;
  }
  out = value;
  return true;
}

// 重复次数：留空 / "0" = 不限（0），其余必须是非负整数且不超过上限。
// 上限取 999：再大对「定时调亮度」没有实际意义，而无限值会让手打的一长串数字变成天文数字。
bool parse_repeat_count(const std::string& text, int& out) {
  const size_t begin = text.find_first_not_of(" \t\r\n");
  if (begin == std::string::npos) {
    out = 0;  // 留空 = 不限
    return true;
  }
  const size_t end = text.find_last_not_of(" \t\r\n");
  int value = 0;
  for (size_t i = begin; i <= end; ++i) {
    const char c = text[i];
    if (c < '0' || c > '9') return false;
    value = value * 10 + (c - '0');
    if (value > 999) return false;
  }
  out = value;
  return true;
}

// 生成不与现有条目冲突的 id（"b1" / "b2" …）。刻意不用时间戳：同一毫秒内连点两次会撞，
// 而 id 是「取消某一条」的唯一句柄，撞了就是删错计划。
std::string next_id(const std::vector<bright_schedule::Entry>& entries) {
  int max_value = 0;
  for (const auto& e : entries) {
    if (e.id.size() < 2 || e.id[0] != 'b') continue;
    int value = 0;
    bool digits_only = true;
    for (size_t i = 1; i < e.id.size(); ++i) {
      const char c = e.id[i];
      if (c < '0' || c > '9') {
        digits_only = false;
        break;
      }
      value = value * 10 + (c - '0');
      if (value > 1000000) {  // 防手改文件写出超长数字后溢出
        digits_only = false;
        break;
      }
    }
    if (digits_only && value > max_value) max_value = value;
  }
  return "b" + std::to_string(max_value + 1);
}

// 立即写盘：快照 → 剪枝 → 原子写。失败时保持脏标记并推迟重试。
bool save(UiState& st) {
  BrightScheduleUi& bs = st.bright_schedule;
  const int64_t now = now_ms();
  bs.persist_seen_revision = bs.revision;

  bright_schedule::Store store;
  store.entries = bs.entries;  // 只写副本：内存里已停用的历史仍可被用户在列表里删掉
  // 写出去的永远不超过保留期：只在启动时剪枝的话，长跑（几天不重启）的机器上文件会一直
  // 留着超期条目。内存不动，因此列表不会在用户眼前跳行。
  bright_schedule::prune(store, now);

  std::string text;
  try {
    // error_handler::replace：目标屏名里若混进非法 UTF-8（驱动给的乱码），dump 默认会抛
    // type_error.316，那会让落盘永久失败。替换掉坏字节即可。
    text = bright_schedule::to_json(store).dump(2, ' ', false,
                                                nlohmann::json::error_handler_t::replace);
  } catch (const std::exception&) {
    text.clear();
  }
  if (text.empty() || !config_store::write_text_file_atomic(store_path(), text)) {
    bs.persist_dirty = true;
    bs.persist_deadline_ms = now + kRetryMs;
    return false;
  }
  bs.persist_dirty = false;
  bs.persist_deadline_ms = 0;
  return true;
}

// 目标屏校验：计划里记的是枚举下标，而拔插显示器会让下标整体漂移。
// 当前真值里找不到该下标时**退回全部屏**并在结果里写明 —— 一条「目标屏不在了」的计划
// 如果直接失败，用户看到的只是「到点了却什么都没发生」。
int resolve_monitor(const UiState& st, int monitor_index, std::string& note) {
  if (monitor_index < 0) return -1;
  if (st.display.monitors.empty()) {
    // 还没拿到过亮度真值（从没进过显示页 / 工作线程没起来）：无法判定，按原下标下发，
    // display::set_brightness 会自己按当前枚举匹配；失败会经 handle_display_result 提示。
    return monitor_index;
  }
  for (const auto& monitor : st.display.monitors) {
    if (monitor.index == monitor_index) return monitor_index;
  }
  note = "目标显示器已断开，已退回全部屏";
  return -1;
}

// 处理本拍到期的条目：批量入队 + 记账。
// 为什么必须批量：display_host 的 apply 槽是覆盖式的（新请求顶掉旧请求），逐条
// request_apply 只会留下最后一条，其余计划的亮度永远不会生效。
void run_due(UiState& st, const std::vector<size_t>& due, int64_t now) {
  struct Target {
    size_t entry_index = 0;
    int percent = 0;
    int monitor = -1;
    std::string note;
  };
  std::vector<Target> targets;
  targets.reserve(due.size());

  for (const size_t index : due) {
    const bright_schedule::Entry& entry = st.bright_schedule.entries[index];
    Target target;
    target.entry_index = index;
    target.percent = entry.percent;
    target.note = "ok";
    target.monitor = resolve_monitor(st, entry.monitor_index, target.note);
    targets.push_back(std::move(target));
  }
  if (targets.empty()) return;

  if (targets.size() == 1) {
    // 单条走 SetBrightness：复用既有的「未检测到可调节亮度」错误提示与按 index 合并语义。
    display_host::request_apply(display_host::ReqKind::SetBrightness, targets[0].percent,
                                targets[0].monitor);
  } else {
    // 多条同拍：按目标屏合并（同一块屏出现多次时后者覆盖前者，与列表顺序一致），
    // 再一次性交给 display_host 逐条写 —— 只占一个覆盖式槽位。
    std::vector<std::pair<int, int>> levels;
    for (const auto& target : targets) {
      const auto it = std::find_if(levels.begin(), levels.end(),
                                   [&](const std::pair<int, int>& item) {
                                     return item.first == target.monitor;
                                   });
      if (it == levels.end()) {
        levels.emplace_back(target.monitor, target.percent);
      } else {
        it->second = target.percent;
      }
    }
    display_host::request_restore_brightness(levels);
  }

  const int64_t offset = power::local_offset_ms();
  for (const auto& target : targets) {
    bright_schedule::apply_fire(st.bright_schedule.entries[target.entry_index], now, offset,
                               target.note);
  }
  mark_changed(st);
}

}  // namespace

void rebuild_rows(UiState& st) {
  BrightScheduleUi& bs = st.bright_schedule;
  if (bs.cached_revision == bs.revision) return;
  bs.cached_revision = bs.revision;
  bs.rows.clear();
  bs.rows.reserve(bs.entries.size());

  const int64_t offset = power::local_offset_ms();
  for (const auto& entry : bs.entries) {
    BrightScheduleUi::Row row;
    row.id = entry.id;
    row.time_text = bright_schedule::time_text(entry);
    row.detail = bright_schedule::detail_text(entry);
    row.next_text =
        entry.next_run_at_ms > 0 ? short_local(entry.next_run_at_ms, offset) : std::string();
    row.active = bright_schedule::is_active(entry);
    bs.rows.push_back(std::move(row));
  }
}

void mark_changed(UiState& st) {
  BrightScheduleUi& bs = st.bright_schedule;
  ++bs.revision;
  rebuild_rows(st);
  // 这里**当场标脏**（而不是只推进修订号、等 tick 判脏）：用户点完「保存」就退出窗口时，
  // 若脏标记要等下一拍心跳才置位，WM_DESTROY 的 flush 会因为「不脏」直接跳过 ——
  // 表现为「刚建的计划重启后不见了」。2s 防抖仍然生效（tick 到点才写盘）。
  bs.persist_dirty = true;
  bs.persist_deadline_ms = now_ms() + kDebounceMs;
  bs.persist_seen_revision = bs.revision;
  // 重绘也在这里发起：到期执行与用户增删都会改列表文案，而心跳跑在重绘门控之前
  // （见 window.cpp 的 kTimerUI），不主动补一帧的话列表要等到下一次交互才更新。
  runtime::invalidate();
}

void init(UiState& st) {
  BrightScheduleUi& bs = st.bright_schedule;
  bs = BrightScheduleUi{};

  const std::string text = config_store::read_text_file(store_path());
  if (!text.empty()) {
    try {
      bright_schedule::Store store = bright_schedule::from_json(nlohmann::json::parse(text));
      bs.entries = std::move(store.entries);
    } catch (const std::exception&) {
      // 语法错误（用户正在手改 / 写到一半掉电）：按空集合处理，不覆盖文件。
      bs.entries.clear();
    }
  }

  const int64_t now = now_ms();
  const int64_t offset = power::local_offset_ms();
  bool changed = false;
  for (auto& entry : bs.entries) {
    if (!entry.enabled) {
      if (entry.next_run_at_ms != 0) {
        entry.next_run_at_ms = 0;
        changed = true;
      }
      continue;
    }
    if (entry.next_run_at_ms > now) continue;  // 还没到点：原样保留

    if (wake_repeat::is_repeating(entry.repeat)) {
      // 重复条目顺延到下一次：**不递减次数** —— 错过的那一响根本没执行，
      // 计进「重复 5 次」会让用户少得到一次真实执行。
      const int64_t due = bright_schedule::next_run_at_ms(entry, now, offset);
      if (due > 0) {
        entry.next_run_at_ms = due;
      } else {
        entry.enabled = false;
        entry.next_run_at_ms = 0;
        entry.last_result = "已过期（无法排下一次）";
      }
      changed = true;
    } else {
      // 一次性：不补执行。启动瞬间突然改亮度比「错过一次」更糟（同 scheduler::restore_plans）。
      entry.enabled = false;
      entry.next_run_at_ms = 0;
      entry.last_result = "已过期（程序未运行）";
      changed = true;
    }
  }

  bs.persist_seen_revision = bs.revision;
  bs.persist_dirty = changed;
  bs.persist_deadline_ms = changed ? now + kDebounceMs : 0;
  rebuild_rows(st);
}

void tick(UiState& st) {
  BrightScheduleUi& bs = st.bright_schedule;
  const int64_t now = now_ms();

  // 1) 判脏（任何增删改与 tick 自己的记账都会推进修订号）。
  if (bs.revision != bs.persist_seen_revision) {
    if (!bs.persist_dirty) {
      bs.persist_dirty = true;
      bs.persist_deadline_ms = now + kDebounceMs;
    }
    bs.persist_seen_revision = bs.revision;
  }

  // 2) 到期判定：整数比较，无系统调用、无分配（n ≤ 32）。
  std::vector<size_t> due;
  for (size_t i = 0; i < bs.entries.size(); ++i) {
    const bright_schedule::Entry& entry = bs.entries[i];
    if (entry.enabled && entry.next_run_at_ms > 0 && entry.next_run_at_ms <= now) {
      due.push_back(i);
    }
  }
  if (!due.empty()) run_due(st, due, now);

  // 3) 防抖落盘。
  if (bs.persist_dirty && now >= bs.persist_deadline_ms) save(st);
}

void flush(UiState& st) {
  if (!st.bright_schedule.persist_dirty) return;
  save(st);
}

bool save_form(UiState& st) {
  BrightScheduleUi& bs = st.bright_schedule;
  bs.error.clear();

  int minute = 0;
  if (!clock_hm::parse_hhmm(bs.time, minute)) {
    bs.error = "时刻格式应为 HH:MM";
    return false;
  }
  int percent = 0;
  if (!parse_percent(bs.percent, percent)) {
    bs.error = "亮度应为 0~100 的整数";
    return false;
  }
  int remaining = 0;
  if (!parse_repeat_count(bs.repeat_count, remaining)) {
    bs.error = "重复次数应为 0~999 的整数（留空或 0 = 不限）";
    return false;
  }
  const wake_repeat::Repeat mode = wake_repeat::from_index(bs.repeat);
  if (mode == wake_repeat::Repeat::Weekly &&
      wake_repeat::normalize_weekdays(bs.weekdays) == 0) {
    // 一个都没勾时 next_due 返回空 → 一条永远不响的计划。当场拒绝，别落一条假设置。
    bs.error = "每周模式至少要选一个星期";
    return false;
  }
  if (static_cast<int>(bs.entries.size()) >= bright_schedule::kMaxEntries) {
    bs.error = "最多只能创建 " + std::to_string(bright_schedule::kMaxEntries) + " 条计划";
    return false;
  }

  bright_schedule::Entry entry;
  entry.id = next_id(bs.entries);
  entry.minute_of_day = minute;
  entry.percent = percent;
  entry.repeat = mode;
  entry.weekdays = wake_repeat::normalize_weekdays(bs.weekdays);
  entry.repeat_remaining = remaining;
  entry.enabled = true;
  entry.created_at_ms = now_ms();
  entry.monitor_index = bs.target_monitor;
  // 设备名只用于展示：执行时不按名字匹配（驱动可能改名字），但列表里「DISPLAY2」比下标
  // 更能让用户确认自己选的是哪块屏。
  for (const auto& monitor : st.display.monitors) {
    if (monitor.index == entry.monitor_index) {
      entry.monitor_name = monitor.name;
      break;
    }
  }

  entry.next_run_at_ms = bright_schedule::next_run_at_ms(entry, now_ms(),
                                                         power::local_offset_ms());
  if (entry.next_run_at_ms <= 0) {
    bs.error = "无法计算下一次执行时间，请检查时刻与重复规则";
    return false;
  }

  bs.entries.push_back(std::move(entry));
  bs.form_open = false;
  bs.time = clock_hm::format_hhmm(minute);  // 回填规范化后的时刻（"7:5" → "07:05"）
  mark_changed(st);
  return true;
}

bool cancel_entry(UiState& st, const std::string& id) {
  BrightScheduleUi& bs = st.bright_schedule;
  const auto before = bs.entries.size();
  bs.entries.erase(std::remove_if(bs.entries.begin(), bs.entries.end(),
                                  [&](const bright_schedule::Entry& entry) {
                                    return entry.id == id;
                                  }),
                   bs.entries.end());
  if (bs.entries.size() == before) return false;
  mark_changed(st);
  return true;
}

}  // namespace gui::bright_schedule_host
