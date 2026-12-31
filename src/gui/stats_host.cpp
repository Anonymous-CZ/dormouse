// 每日统计宿主实现（设计说明见 stats_host.h）。
#include "gui/stats_host.h"

#include <array>
#include <string>

#include <windows.h>

#include "config_store.h"
#include "gui/ui_ids.h"  // 也提供 now_ms()：落盘防抖的时钟
#include "keyboard_count.h"
#include "keyboard_heat_math.h"
#include "mouse_count.h"
#include "nlohmann/json.hpp"

namespace gui::stats_host {

namespace {

// 落盘间隔：与 Tools3000 StatsManager 的「10 秒一刷」同一量级。打字时不必每拍写盘，
// 但崩溃 / 强杀最多只丢 10 秒的计数。
constexpr int64_t kFlushIntervalMs = 10000;
// 写失败后的重试间隔（磁盘满 / 权限被拒时不要每拍打盘）。
constexpr int64_t kRetryMs = 5000;

stats_daily::Store g_store;
int g_tracked_day = 0;   // g_store 里「今天」是哪一天（跨天判定用）
bool g_dirty = false;
int64_t g_deadline_ms = 0;

std::wstring stats_path() { return config_store::data_file_path(L"stats_daily.json"); }

int local_day() {
  SYSTEMTIME st;
  ::GetLocalTime(&st);
  return keyboard_heat::encode_day(st.wYear, st.wMonth, st.wDay);
}

// 读文件 → 解析。任何一步失败都按「没有历史」处理，绝不让程序起不来（与 plan_host 同款）。
stats_daily::Store load_store() {
  const std::string text = config_store::read_text_file(stats_path());
  if (text.empty()) return stats_daily::Store{};
  try {
    return stats_daily::from_json(nlohmann::json::parse(text));
  } catch (const std::exception&) {
    // 语法错误（正在手改 / 写到一半掉电）：不覆盖文件，也不认为它有内容。
    return stats_daily::Store{};
  }
}

bool save_now() {
  std::string text;
  try {
    // error_handler::replace：手改过的文件里混进非法 UTF-8 时，dump 默认会抛 type_error.316，
    // 那会让落盘永久失败（与 plan_host 同一处坑）。替换掉坏字节即可。
    text = stats_daily::to_json(g_store)
               .dump(2, ' ', false, nlohmann::json::error_handler_t::replace);
  } catch (const std::exception&) {
    text.clear();
  }
  if (text.empty() || !config_store::write_text_file_atomic(stats_path(), text)) {
    g_dirty = true;
    g_deadline_ms = now_ms() + kRetryMs;
    return false;
  }
  g_dirty = false;
  g_deadline_ms = 0;
  return true;
}

// 有变化就标脏，并（在尚未排期时）排一次落盘。**不刷新已排好的期限**：
// 打字时实时计数每拍都在变，若每次都往后推，落盘就永远不会发生。
void mark_dirty() {
  g_dirty = true;
  if (g_deadline_ms == 0) g_deadline_ms = now_ms() + kFlushIntervalMs;
}

// 把两个计数模块的实时值并进「今天」那条。返回是否有变化。
bool merge_live() {
  const keyboard_count::Snapshot kbd = keyboard_count::snapshot();
  const mouse_count::Snapshot ms = mouse_count::snapshot();
  // 日期以计数模块为准（它自己会在跨天时清零），拿不到时退回系统日期。
  const int today = kbd.day != 0 ? static_cast<int>(kbd.day) : local_day();
  bool changed = false;

  if (g_tracked_day != today) {
    // 跨天：昨天的条目已经在上一拍合并过（值就是最终值），这里只需换到新的一天，
    // 并丢掉昨天的 VK 分布（历史只留总数）。
    g_tracked_day = today;
    stats_daily::drop_keymap_unless(g_store, today);
    changed = true;
  }

  stats_daily::DayStat d;
  d.day = today;
  d.keys = kbd.total;
  // 分小时计数（3.43.x）：与 keys 同一套「绝对值合并」—— 基数已由 restore_day 写回计数模块，
  // 这里取的是「今日到目前为止」的累计值，因此不会重复累计也不会丢。
  d.hourly = kbd.hourly;
  d.left_clicks = ms.left_clicks;
  d.right_clicks = ms.right_clicks;
  d.middle_clicks = ms.middle_clicks;
  d.x1_clicks = ms.x1_clicks;
  d.x2_clicks = ms.x2_clicks;
  d.scrolls = ms.scrolls;
  d.mouse_px = ms.distance_px;
  const stats_daily::DayStat* cur = stats_daily::find(g_store, today);
  if (cur == nullptr || cur->keys != d.keys || cur->hourly != d.hourly ||
      cur->left_clicks != d.left_clicks || cur->right_clicks != d.right_clicks ||
      cur->middle_clicks != d.middle_clicks || cur->x1_clicks != d.x1_clicks ||
      cur->x2_clicks != d.x2_clicks || cur->scrolls != d.scrolls ||
      cur->mouse_px != d.mouse_px) {
    changed = true;
  }
  stats_daily::upsert(g_store, d);

  // 今天的 VK 分布：只在有按键时写（全 0 时保留日期会让「重启恢复」以为今天有分布）。
  if (kbd.total > 0) {
    if (g_store.today_keymap_day != today || g_store.today_keymap != kbd.counts) changed = true;
    g_store.today_keymap = kbd.counts;
    g_store.today_keymap_day = today;
  }
  return changed;
}

}  // namespace

int today_day() { return local_day(); }

void init() {
  g_store = load_store();
  g_tracked_day = local_day();
  g_dirty = false;
  g_deadline_ms = 0;

  const stats_daily::DayStat* today = stats_daily::find(g_store, g_tracked_day);
  if (today == nullptr) return;

  // 恢复今天的基数：重启后今日按键 / 点击 / 轨迹接着上次累加（需求第 6 条）。
  // 分小时计数（3.43.x）一并恢复 —— 否则重启后今日档折线会从 0 重来（或者更糟：把
  // 上一次会话的小时数据当成今天全部覆盖掉）。
  std::array<std::uint32_t, keyboard_heat::kVkCount> counts{};
  if (g_store.today_keymap_day == g_tracked_day) counts = g_store.today_keymap;
  keyboard_count::restore_day(g_tracked_day, counts, today->keys, today->hourly);
  // 点击细分（左 / 右 / 中 / 侧键1 / 侧键2 + 滚轮）逐键恢复：漏一个就会出现
  // 「重启后中键次数归零、总点击却还在」这种自相矛盾的浮卡。
  mouse_count::Snapshot saved;
  saved.left_clicks = today->left_clicks;
  saved.right_clicks = today->right_clicks;
  saved.middle_clicks = today->middle_clicks;
  saved.x1_clicks = today->x1_clicks;
  saved.x2_clicks = today->x2_clicks;
  saved.scrolls = today->scrolls;
  saved.distance_px = today->mouse_px;
  saved.day = g_tracked_day;
  mouse_count::restore_day(g_tracked_day, saved);
}

void tick() {
  const int before = g_tracked_day;
  const bool changed = merge_live();
  if (changed) mark_dirty();
  // 跨天那一拍立刻落盘：昨天的最终值只在这一刻之前有效，拖到 10 秒后万一被强杀就丢了。
  if (g_tracked_day != before) {
    save_now();
    return;
  }
  if (!g_dirty) return;
  if (now_ms() < g_deadline_ms) return;
  save_now();
}

void flush() {
  if (merge_live()) mark_dirty();
  if (!g_dirty) return;
  save_now();
}

stats_daily::Store snapshot() {
  if (merge_live()) mark_dirty();
  return g_store;
}

void reset_today() {
  keyboard_count::reset_day();
  mouse_count::reset_day();

  const int today = local_day();
  stats_daily::DayStat d;  // 全 0：历史里仍保留今天这一条（否则「重置」看起来像丢了一天）
  d.day = today;
  stats_daily::upsert(g_store, d);
  g_store.today_keymap.fill(0);
  g_store.today_keymap_day = today;
  g_tracked_day = today;
  g_dirty = true;
  g_deadline_ms = 0;
  save_now();
}

}  // namespace gui::stats_host
