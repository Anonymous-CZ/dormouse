// 「定时亮度」计划的纯逻辑层（不 include <windows.h>，可由 test_bright_schedule_store 独立链接）。
//
// 背景（3.22.0）：「显示与音量」页新增定时调控亮度：到点把全部屏或某一块屏设为指定百分比。
// 它既不是电源动作（不需要 RTC 唤醒，也不该让 scheduler 的 Action 枚举多出一个与电源无关的
// 分支），也不属于软件控制（program_host 只认软件 profile），因此单开这一层：
//   · 这里只负责「记录结构 + JSON 往返 + 下一次到点 + 触发记账 + 剪枝」，不碰文件系统、
//     不碰显示器、不碰 UI；
//   · 文件读写与定时判定在 gui/bright_schedule_host，亮度写入在 display_host 工作线程。
//
// 重复语义**完全复用** wake_repeat::Spec（一次性 / 每天 / 工作日 / 每周指定星期 + 剩余次数），
// 与电源计划、软件计划同源：next_due 是「下一次到点」的唯一算法，next_spec_after_fire 是
// 「还有没有下一条」的唯一判据。这里**不要**再写一遍星期推进或次数递减 —— 两条链路各写一份
// 历法，迟早在夏令时或「最后一次被静默跳过」上表现出不对称的缺陷。
//
// 容错原则与 plan_store 一致：存储文件被手改坏（乱码取值 / 类型不符 / 字段缺失）一律回退
// 默认值，**绝不抛异常** —— 恢复路径抛异常等于程序起不来，代价远大于丢一条计划。
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "nlohmann/json.hpp"
#include "wake_repeat.h"

namespace bright_schedule {

// 条目上限。页面是单卡片列表（不像计划中心那样有独立页），几十条已经超出「扫一眼」的容量；
// 给个硬上限同时兜住「手改文件塞一万条」导致每拍遍历变慢的情形。
inline constexpr int kMaxEntries = 32;

// 剪枝保留期：与 plan_store 同一口径（创建与最后一次执行都超过它才删）。
inline constexpr int64_t kRetentionMs = 7LL * 24 * 60 * 60 * 1000;

// 一条定时亮度计划。
struct Entry {
  std::string id;
  // 目标屏：monitor_index 是 display::MonitorBrightness::index（枚举序），-1 = 全部屏。
  // monitor_name 只是「插屏前后 index 会漂」时给人看的原始设备名（"DISPLAY2"），
  // 执行时**不按它匹配**（name 也可能被驱动重命名），只用于列表展示与失效提示。
  int monitor_index = -1;
  std::string monitor_name;
  // 定点分钟数（HH*60+MM）。与 Spec::minute_of_day 同源，一次性模式也用它。
  int minute_of_day = 8 * 60;
  // 目标亮度百分比（0~100）。设备档位换算仍由 display::set_brightness 内部处理，
  // 这里只存界面语义的百分比 —— 存档里出现 0~255 的原始档位会在换屏后变成另一个亮度。
  int percent = 50;
  wake_repeat::Repeat repeat = wake_repeat::Repeat::Once;
  // Weekly 生效：bit0 = 周日 … bit6 = 周六；其余模式忽略。
  uint8_t weekdays = wake_repeat::kWeekdaysMask;
  // 剩余触发次数：0 = 不限；n>0 = 还会触发 n 次（含已排定未触发的那一次）。
  int repeat_remaining = 0;
  bool enabled = true;
  int64_t next_run_at_ms = 0;
  int64_t last_run_at_ms = 0;
  int64_t created_at_ms = 0;
  // 最近一次执行结果的短文案（"ok" / "显示器已断开，已退回全部屏" / "已过期（程序未运行）"）。
  std::string last_result;

  // 本条的重复日程（Spec 视图）。next_run 与续排判据都只认它，别处不要再手工拼四个字段
  // —— 少拼一个就是「Weekly 排出来变成每天」这类静默错。
  wake_repeat::Spec spec() const {
    wake_repeat::Spec s;
    s.mode = repeat;
    s.minute_of_day = minute_of_day;
    s.weekdays = weekdays;
    s.remaining = repeat_remaining;
    return s;
  }
};

struct Store {
  std::vector<Entry> entries;
};

// 字段归一（读盘、接表单、执行前都用它）：percent 钳到 0~100、minute 钳到 0~1439、
// 掩码清高位、次数负数按 0（不限）。只做钳制不做纠正 —— 越界的时刻不该被静默改成别的时刻。
void normalize_entry(Entry& entry);

// 下一次到点时刻（**严格晚于** now_ms）；无法排出（时刻非法 / Weekly 掩码为空）返回 0。
// 一次性走 timeutil::resolve_at（今天该时刻，已过则明天），重复走 wake_repeat::next_due。
// 两条路径都按本地墙钟换算，与既有两条计划链路同一个口径。
int64_t next_run_at_ms(const Entry& entry, int64_t now_ms, int64_t offset_ms);

// 记一次触发：写 last_run / last_result，并推进到下一次。返回「之后还有没有下一次」。
// 收链（一次性 / 次数用尽 / 排不出下一次）时 enabled=false、next_run_at_ms=0：
// 判据只有 wake_repeat::next_spec_after_fire 这一处，别在这里再数字数。
bool apply_fire(Entry& entry, int64_t now_ms, int64_t offset_ms, const std::string& result);

// 列表展示用的文案（页面按列拼接，避免把「时刻 / 亮度 / 目标」塞进一份整串里再拆）。
std::string time_text(const Entry& entry);
std::string target_text(const Entry& entry);
// 重复方式描述（不含时刻）："一次性" / "每天" / "工作日" / "每周 一三五" + " · 剩余 N 次"。
std::string repeat_text(const Entry& entry);
// 不含时刻的一行描述："每天 · 50% · 全部屏" / "每周 一三五 · 剩余 3 次 · 80% · DISPLAY2"。
// 列表行把时刻单独成一列，detail_text 刻意不重复它（否则同一行出现两次 08:00）。
std::string detail_text(const Entry& entry);
// 完整一句（行内悬浮提示 / 日志）："一次性 07:05 · 30% · 全部屏"。
std::string describe(const Entry& entry);

// 是否「还会自动执行」：启用且有下一次到点。与 plan_center 的 active 同一语义。
bool is_active(const Entry& entry);

// 序列化。外层带 schemaVersion，便于以后改格式时识别（当前写 1）。
nlohmann::json to_json(const Store& store);

// 反序列化。任何字段缺失 / 类型不符 / 取值无法识别都回退默认值，不抛异常。
Store from_json(const nlohmann::json& value);

// 剪枝：删除「已停用，且创建时间与最后执行时间都超过 retention_ms」的条目，返回删除条数。
// 只清已停用的历史：正在生效的重复计划即便创建很久也不能删（那等于静默关掉用户的日程）。
int prune(Store& store, int64_t now_ms, int64_t retention_ms = kRetentionMs);

}  // namespace bright_schedule
