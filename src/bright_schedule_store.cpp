// 定时亮度计划的纯逻辑实现（设计与容错原则见 bright_schedule_store.h）。
#include "bright_schedule_store.h"

#include <algorithm>
#include <cmath>
#include <exception>
#include <string>

#include "clock_hm.h"
#include "timeutil.h"

namespace bright_schedule {

namespace {

// 数字字段读取：类型不符 / 缺失 / 超出可表示范围一律回退，绝不抛异常。
// （与 plan_store 的同类工具逐字同款：两个存储文件被手改坏时的表现必须一致。）
template <typename T>
T read_number(const nlohmann::json& obj, const char* key, T fallback) {
  const auto it = obj.find(key);
  if (it == obj.end() || !it->is_number()) return fallback;
  try {
    const double value = it->get<double>();
    if (!std::isfinite(value)) return fallback;
    return static_cast<T>(value);
  } catch (const std::exception&) {
    return fallback;
  }
}

std::string read_string(const nlohmann::json& obj, const char* key, const std::string& fallback) {
  const auto it = obj.find(key);
  if (it == obj.end() || !it->is_string()) return fallback;
  try {
    return it->get<std::string>();
  } catch (const std::exception&) {
    return fallback;
  }
}

// 布尔字段读取。刻意**不用** json::value("enabled", true)：那个模板在类型不符时会抛
// type_error.302 —— 一条手改成 "yes" 的记录就能让整个存储文件读不进来（恢复路径抛异常
// 等于程序起不来），这正是本层承诺绝不发生的事。数字按「非零为真」处理，其余类型回退。
bool read_bool(const nlohmann::json& obj, const char* key, bool fallback) {
  const auto it = obj.find(key);
  if (it == obj.end()) return fallback;
  if (it->is_boolean()) return it->get<bool>();
  if (it->is_number()) return it->get<double>() != 0.0;
  return fallback;
}

}  // namespace

void normalize_entry(Entry& entry) {
  if (entry.percent < 0) entry.percent = 0;
  if (entry.percent > 100) entry.percent = 100;
  entry.minute_of_day = clock_hm::normalize_minute_of_day(entry.minute_of_day);
  entry.weekdays = wake_repeat::normalize_weekdays(entry.weekdays);
  if (entry.repeat_remaining < 0) entry.repeat_remaining = 0;
  // index 只允许 -1 或非负；其它负值是手改文件 / 旧版本残留，按「全部屏」兜底
  // （比按 0 号屏兜底安全：设备不存在时 0 号屏写下发只会整条失败）。
  if (entry.monitor_index < -1) entry.monitor_index = -1;
  if (entry.next_run_at_ms < 0) entry.next_run_at_ms = 0;
  if (entry.last_run_at_ms < 0) entry.last_run_at_ms = 0;
  if (entry.created_at_ms < 0) entry.created_at_ms = 0;
}

int64_t next_run_at_ms(const Entry& entry, int64_t now_ms, int64_t offset_ms) {
  if (!entry.enabled) return 0;
  if (wake_repeat::is_repeating(entry.repeat)) {
    // 重复模式统一交给 wake_repeat::next_due：逐日推进、按本地墙钟判星期、严格晚于 now。
    // 掩码为空（Weekly 一个都没勾）时它返回 nullopt —— 这里不猜一个默认星期，直接判定
    // 「排不出下一次」，由调用方按无效计划处理。
    const auto due =
        wake_repeat::next_due(entry.spec(), now_ms, offset_ms);
    return due.value_or(0);
  }
  // 一次性：按「今天该时刻；已过则明天」求值。resolve_at 对非法文本抛异常，
  // 而本层承诺不抛，因此就地兜成 0（= 排不出）。
  try {
    const std::string text = clock_hm::format_hhmm(entry.minute_of_day);
    return timeutil::resolve_at(text, now_ms, offset_ms);
  } catch (const std::exception&) {
    return 0;
  }
}

bool apply_fire(Entry& entry, int64_t now_ms, int64_t offset_ms, const std::string& result) {
  // last_run 记「计划时刻」而不是「实际执行时刻」：心跳有 200ms~1s 档位，实际时刻会漂，
  // 而列表要展示的是用户设的那一次（与 program_host 的 lastRunAtMs 同一口径）。
  entry.last_run_at_ms = entry.next_run_at_ms > 0 ? entry.next_run_at_ms : now_ms;
  entry.last_result = result;

  const auto next = wake_repeat::next_spec_after_fire(entry.spec());
  if (!next.has_value()) {
    // 一次性，或次数刚好用尽：本条照常执行过，执行完不再续排。
    entry.enabled = false;
    entry.next_run_at_ms = 0;
    return false;
  }
  const auto due = wake_repeat::next_due(*next, now_ms, offset_ms);
  if (!due.has_value()) {
    // 理论上不可达（Weekly 掩码在保存时已校验非空），兜底与收链同款：
    // 留一条永远排不出下一次的计划，界面会一直显示「待执行」却永不触发。
    entry.enabled = false;
    entry.next_run_at_ms = 0;
    return false;
  }
  entry.repeat_remaining = next->remaining;
  entry.next_run_at_ms = *due;
  return true;
}

std::string time_text(const Entry& entry) {
  return clock_hm::format_hhmm(entry.minute_of_day);
}

std::string target_text(const Entry& entry) {
  if (entry.monitor_index < 0) return "全部屏";
  if (!entry.monitor_name.empty()) return entry.monitor_name;
  return "屏 #" + std::to_string(entry.monitor_index);
}

std::string repeat_text(const Entry& entry) {
  if (!wake_repeat::is_repeating(entry.repeat)) return "一次性";
  std::string text = wake_repeat::display_name(entry.repeat);
  if (entry.repeat == wake_repeat::Repeat::Weekly) {
    // 与 wake_repeat::describe 同一份勾选展示：从周日开始遍历，与掩码位序一致。
    const uint8_t mask = wake_repeat::normalize_weekdays(entry.weekdays);
    text += " ";
    bool any = false;
    for (int wd = 0; wd < 7; ++wd) {
      if ((mask & (1u << wd)) == 0) continue;
      text += wake_repeat::weekday_label(wd);
      any = true;
    }
    if (!any) text += "（未选星期）";
  }
  if (entry.repeat_remaining > 0) {
    text += " · 剩余 " + std::to_string(entry.repeat_remaining) + " 次";
  }
  return text;
}

std::string detail_text(const Entry& entry) {
  return repeat_text(entry) + " · " + std::to_string(entry.percent) + "% · " +
         target_text(entry);
}

std::string describe(const Entry& entry) {
  // 时刻的位置与 wake_repeat::describe 一致（重复模式在描述中间，一次性在最前），
  // 这样日志里读起来与计划中心的列表描述同形；detail_text 则专门给列表行用（不含时刻）。
  std::string text = wake_repeat::describe(entry.spec());
  if (text.empty()) {
    // 一次性计划的 describe() 是空串（计划中心里那一行就只剩标题），但定时亮度的列表
    // 需要每行都能读到时刻，因此这里补一段「一次性 HH:MM」而不是留空。
    text = "一次性 " + time_text(entry) + " · " + std::to_string(entry.percent) + "% · " +
           target_text(entry);
    return text;
  }
  text += " · " + std::to_string(entry.percent) + "% · " + target_text(entry);
  return text;
}

bool is_active(const Entry& entry) { return entry.enabled && entry.next_run_at_ms > 0; }

nlohmann::json to_json(const Store& store) {
  nlohmann::json entries = nlohmann::json::array();
  for (const auto& e : store.entries) {
    entries.push_back(nlohmann::json{
        {"id", e.id},
        {"minuteOfDay", e.minute_of_day},
        {"percent", e.percent},
        {"monitorIndex", e.monitor_index},
        {"monitorName", e.monitor_name},
        // 重复日程跟着条目走（与 plan_store 一致）：写字符串便于肉眼核对。
        {"repeat", wake_repeat::to_str(e.repeat)},
        {"weekdays", e.weekdays},
        {"repeatRemaining", e.repeat_remaining},
        {"enabled", e.enabled},
        {"nextRunAtMs", e.next_run_at_ms},
        {"lastRunAtMs", e.last_run_at_ms},
        {"createdAtMs", e.created_at_ms},
        {"lastResult", e.last_result},
    });
  }
  return nlohmann::json{{"schemaVersion", 1}, {"entries", std::move(entries)}};
}

Store from_json(const nlohmann::json& value) {
  Store store;
  if (!value.is_object()) return store;
  const auto it = value.find("entries");
  if (it == value.end() || !it->is_array()) return store;

  for (const auto& item : *it) {
    if (!item.is_object()) continue;
    Entry e;
    e.id = read_string(item, "id", "");
    // id 是删除与「点行内取消」的唯一句柄：没有 id 的条目无法被用户取消，
    // 只会永远留在列表里，因此读入时就丢掉（与 program_store 同一判据）。
    if (e.id.empty()) continue;
    e.minute_of_day = read_number<int>(item, "minuteOfDay", e.minute_of_day);
    e.percent = read_number<int>(item, "percent", e.percent);
    e.monitor_index = read_number<int>(item, "monitorIndex", -1);
    e.monitor_name = read_string(item, "monitorName", "");
    e.repeat = wake_repeat::parse(read_string(item, "repeat", "once"));
    // 掩码先收进 int 再显式窄化：直接赋 uint8_t 会触发 C4244（可能丢数据）告警，
    // 而这里的「丢失」正是有意的（越界位由 normalize_entry 清掉）。
    const int mask = read_number<int>(item, "weekdays", static_cast<int>(wake_repeat::kWeekdaysMask));
    e.weekdays = static_cast<uint8_t>(mask);
    e.repeat_remaining = read_number<int>(item, "repeatRemaining", 0);
    e.enabled = read_bool(item, "enabled", true);
    e.next_run_at_ms = read_number<int64_t>(item, "nextRunAtMs", 0);
    e.last_run_at_ms = read_number<int64_t>(item, "lastRunAtMs", 0);
    e.created_at_ms = read_number<int64_t>(item, "createdAtMs", 0);
    e.last_result = read_string(item, "lastResult", "");
    normalize_entry(e);
    store.entries.push_back(std::move(e));
    if (static_cast<int>(store.entries.size()) >= kMaxEntries) break;
  }
  return store;
}

int prune(Store& store, int64_t now_ms, int64_t retention_ms) {
  const auto expired = [&](int64_t ts) { return ts > 0 && ts + retention_ms < now_ms; };
  const size_t before = store.entries.size();
  store.entries.erase(std::remove_if(store.entries.begin(), store.entries.end(),
                                     [&](const Entry& e) {
                                       // 生效中的条目一律保留：删掉一条还在续排的日程，
                                       // 用户看到的只是「我的计划不见了」，而它本会继续执行。
                                       if (is_active(e)) return false;
                                       // 两个时间里**有任何一个**还在保留期内就留（与
                                       // plan_store 的「取较晚者」同一取向）。
                                       const bool created_old = expired(e.created_at_ms);
                                       const bool run_old = expired(e.last_run_at_ms);
                                       if (e.last_run_at_ms > 0) return created_old && run_old;
                                       return created_old;
                                     }),
                    store.entries.end());
  return static_cast<int>(before - store.entries.size());
}

}  // namespace bright_schedule
