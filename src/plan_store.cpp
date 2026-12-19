// 计划持久化纯逻辑实现（设计与容错原则见 plan_store.h）。
#include "plan_store.h"

#include <algorithm>
#include <cmath>

namespace plan_store {

namespace {

// 数字字段读取：类型不符 / 缺失 / 超出可表示范围一律回退，绝不抛异常。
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

// 无法识别的动作回退到 sleep，无法识别的状态回退到 cancelled。
// 两者一起构成「读不懂的条目一律惰性」：status 不是待执行/已布防，就永远不会被 tick 拿去
// 执行电源动作 —— 一条手改坏的记录宁可变成不可见的死历史，也不能让机器莫名断电。
std::string normalize_action(const std::string& s) {
  if (s == "hibernate" || s == "sleep" || s == "wake") return s;
  return "sleep";
}

std::string normalize_status(const std::string& s) {
  // "late"：到点时机器在睡、没按时醒过来（3.38.0 新增，见 wake_outcome.h）。
  // 它同样是惰性的（不会被 tick 拿去执行电源动作），但要保留 —— 丢掉就又变回
  // 「已执行」，用户会以为那次唤醒成功过。
  if (s == "scheduled" || s == "armed" || s == "fired" || s == "late" || s == "cancelled") {
    return s;
  }
  return "cancelled";
}

}  // namespace

nlohmann::json to_json(const Store& store) {
  nlohmann::json plans = nlohmann::json::array();
  for (const auto& p : store.plans) {
    plans.push_back(nlohmann::json{
        {"id", p.id},
        {"action", p.action},
        {"label", p.label},
        {"dueAtMs", p.due_at_ms},
        {"createdAtMs", p.created_at_ms},
        {"status", p.status},
        // 重复日程跟着条目走（与 scheduler::Schedule 一致）：写字符串便于肉眼核对。
        {"repeat", wake_repeat::to_str(p.repeat)},
        {"repeatMinute", p.repeat_minute_of_day},
        // 3.14.0 新增：周几掩码与剩余次数（0 = 不限）。旧版本读这份文件时忽略它们，
        // 新版本读旧文件时取默认值，双向兼容。
        {"repeatWeekdays", p.repeat_weekdays},
        {"repeatRemaining", p.repeat_remaining},
    });
  }
  return nlohmann::json{{"schemaVersion", 1}, {"plans", std::move(plans)}};
}

Store from_json(const nlohmann::json& value) {
  Store store;
  if (!value.is_object()) return store;
  const auto it = value.find("plans");
  if (it == value.end() || !it->is_array()) return store;

  for (const auto& item : *it) {
    if (!item.is_object()) continue;
    Plan p;
    p.id = read_string(item, "id", "");
    p.action = normalize_action(read_string(item, "action", "sleep"));
    p.label = read_string(item, "label", "");
    p.due_at_ms = read_number<int64_t>(item, "dueAtMs", 0);
    p.created_at_ms = read_number<int64_t>(item, "createdAtMs", 0);
    p.status = normalize_status(read_string(item, "status", "cancelled"));
    p.repeat = wake_repeat::parse(read_string(item, "repeat", "once"));
    p.repeat_minute_of_day =
        wake_repeat::normalize_minute_of_day(read_number<int>(item, "repeatMinute", 0));
    // 3.14.0 新增字段：缺失 / 类型不符 / 越界都回退（掩码清高位，次数负数按「不限」）。
    // 先收进 int 再显式窄化：直接赋给 uint8_t 会触发 C4244（可能丢失数据）警告，
    // 而这里的「丢失」正是有意的（越界位由 normalize_weekdays 清掉）。
    const int weekday_mask = read_number<int>(item, "repeatWeekdays", 0);
    p.repeat_weekdays = wake_repeat::normalize_weekdays(static_cast<uint8_t>(weekday_mask));
    const int remaining = read_number<int>(item, "repeatRemaining", 0);
    p.repeat_remaining = remaining > 0 ? remaining : 0;
    store.plans.push_back(std::move(p));
  }
  return store;
}

int prune(Store& store, int64_t now_ms, int64_t retention_ms) {
  const auto expired = [&](int64_t ts) { return ts > 0 && ts + retention_ms < now_ms; };
  const size_t before = store.plans.size();
  store.plans.erase(std::remove_if(store.plans.begin(), store.plans.end(),
                                   [&](const Plan& p) {
                                     // 取较晚者：两个时间都超期才删。
                                     return expired(p.created_at_ms) && expired(p.due_at_ms);
                                   }),
                    store.plans.end());
  return static_cast<int>(before - store.plans.size());
}

}  // namespace plan_store
