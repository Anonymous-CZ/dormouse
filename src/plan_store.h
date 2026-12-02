// 计划持久化的纯逻辑层（比照 program_store）：
//   · 只负责「JSON 树 ↔ 计划集合」与 7 天剪枝，**不碰文件系统、不 include <windows.h>**，
//     可由 test_plan_store 独立链接；
//   · 文件读写（%APPDATA%\hibernate-ctl\plans.json）在 gui/plan_host 里，走 config_store 的
//     通用基元。
//
// 为什么单独一个文件而不是塞进 config.toml：
//   · config.toml 是给人手改的配置（主题 / 开关 / 间隔），而计划是带历史的运行数据，
//     混在一起会让配置文件迅速变得不可读，也让 7 天剪枝这类批量清理显得很怪；
//   · TOML 子集（toml_lite）对嵌套数组表的支持刻意保守，用 JSON 文件更直白。
//
// 容错原则：存储文件被手改坏（乱码取值 / 类型不符 / 字段缺失）一律回退默认值，
// **绝不抛异常** —— 恢复路径抛异常等于程序起不来，代价远大于丢一条历史记录。
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "nlohmann/json.hpp"
#include "wake_repeat.h"

namespace plan_store {

// 保留期：创建时间与到期时间**取较晚者**超过它才允许清理（见 prune）。
inline constexpr int64_t kRetentionMs = 7LL * 24 * 60 * 60 * 1000;

// 磁盘上的一条计划。字段与 scheduler::Schedule 一一对应，但 action / status 用字符串保存
// （与对外 API / 日志里的取值完全一致），这样本模块不必链接 scheduler.cpp。
struct Plan {
  std::string id;
  std::string action = "sleep";      // "hibernate" / "sleep" / "wake"
  std::string label;
  int64_t due_at_ms = 0;
  int64_t created_at_ms = 0;
  std::string status = "scheduled";  // "scheduled" / "armed" / "fired" / "cancelled"
  wake_repeat::Repeat repeat = wake_repeat::Repeat::Once;
  int repeat_minute_of_day = 0;
  // 3.14.0：Weekly 的周几掩码与剩余次数（0 = 不限）。旧文件里没有这两个字段，
  // 读出来就是下面的默认值 —— 与 3.13.0 的行为逐字一致。
  uint8_t repeat_weekdays = 0;
  int repeat_remaining = 0;

  // 该条的重复日程（Spec 视图）；写入与续排都只认这一份。
  wake_repeat::Spec repeat_spec() const {
    wake_repeat::Spec spec;
    spec.mode = repeat;
    spec.minute_of_day = repeat_minute_of_day;
    spec.weekdays = repeat_weekdays;
    spec.remaining = repeat_remaining;
    return spec;
  }
};

struct Store {
  std::vector<Plan> plans;
};

// 序列化。外层带 schemaVersion，便于以后改格式时识别（当前只写 1）。
nlohmann::json to_json(const Store& store);

// 反序列化。任何字段缺失 / 类型不符 / 取值无法识别都回退默认值，不抛异常。
Store from_json(const nlohmann::json& value);

// 剪枝：删除「创建时间与到期时间**都**超过 retention_ms」的条目，返回删除条数。
// 取较晚者而不是只看创建时间：一条 8 天前创建、但明天才到期的唤醒计划不该被删掉
//（休眠/睡眠类计划同理）。时刻为 0（字段缺失）的条目按「不参与判定」处理，保守保留。
int prune(Store& store, int64_t now_ms, int64_t retention_ms = kRetentionMs);

}  // namespace plan_store
