// 单元测试：键盘热力图纯逻辑（src/keyboard_heat_math.h）。
//
// 覆盖点（每一条都对应一个「只看截图 / 只在真机上根本发现不了」的症状）：
//   1) 色阶档位映射：count / intensity → 档位 0..4。档位阈值写错会让「中频键」和「巅峰键」
//      挤成同一种颜色，热力分布失去层次 —— 而截图里只是一片紫，看不出是代码错了还是没人打字。
//   2) 按键 → KeyDef 合并统计：一个键帽绑定多枚 vkCode（左右 Shift/Ctrl/Alt 的专用码 + 通用码），
//      必须逐桶相加。漏合并会让左 Shift 明明按了很多却始终显示冷色。
//   3) 最高频键：遍历全键盘取最大合并计数（并列取先出现的）。若只数原始 VK 桶而不按 KeyDef
//      合并，最高频键会算偏（例如把左 Shift 拆成两半各自落选）。
//   4) 跨天清零判定：已记录日期与当前日期不同即应清零，首次（0）不清。不清则「今日」数据虚高。
#include <cstdint>
#include <cstdio>
#include <iterator>
#include <string>

#include "keyboard_heat_math.h"

namespace {

int g_fail = 0;

#define CHECK(cond, name)                                                     \
  do {                                                                        \
    if (cond) {                                                               \
      std::printf("[PASS] %s\n", name);                                       \
    } else {                                                                  \
      std::printf("[FAIL] %s\n", name);                                       \
      ++g_fail;                                                               \
    }                                                                         \
  } while (0)

using namespace keyboard_heat;

// 找布局里某个 label 的键帽（同 label 可能多处，取第一处；配合 full_name 用）。
const KeyDef* find_key(const char* full_name) {
  for (const auto& item : kMainFRow) {
    if (!item.gap && item.key.full_name && std::string(item.key.full_name) == full_name)
      return &item.key;
  }
  auto scan = [&](const KeyDef* arr, int n) -> const KeyDef* {
    for (int i = 0; i < n; ++i) {
      if (arr[i].full_name && std::string(arr[i].full_name) == full_name) return &arr[i];
    }
    return nullptr;
  };
  const KeyDef* r = nullptr;
  if ((r = scan(kNumRow, static_cast<int>(std::size(kNumRow))))) return r;
  if ((r = scan(kQwertyRow, static_cast<int>(std::size(kQwertyRow))))) return r;
  if ((r = scan(kAsdfRow, static_cast<int>(std::size(kAsdfRow))))) return r;
  if ((r = scan(kZxcvRow, static_cast<int>(std::size(kZxcvRow))))) return r;
  if ((r = scan(kBottomRow, static_cast<int>(std::size(kBottomRow))))) return r;
  if ((r = scan(kNavSysRow, static_cast<int>(std::size(kNavSysRow))))) return r;
  return nullptr;
}

void test_heat_levels() {
  // 空闲：只要有计数就不会是 0 档；0 档只由 count==0 触发（与 intensity 无关）。
  CHECK(heat_level(0, 0.0f) == 0, "count=0 → 空闲档");
  CHECK(heat_level(0, 1.0f) == 0, "count=0 即使 intensity=1 仍是空闲档");

  // 四档阈值：s = pow(intensity, 0.45)，阈值 0.28 / 0.60 / 0.88。
  CHECK(heat_level(1, 0.00f) == 1, "intensity=0 → 1 档（冷）");
  CHECK(heat_level(1, 0.05f) == 1, "0.05 → 1 档");
  CHECK(heat_level(1, 0.10f) == 2, "0.10 → 2 档");
  CHECK(heat_level(1, 0.30f) == 2, "0.30 → 2 档");
  CHECK(heat_level(1, 0.45f) == 3, "0.45 → 3 档");
  CHECK(heat_level(1, 0.70f) == 3, "0.70 → 3 档");
  CHECK(heat_level(1, 0.85f) == 4, "0.85 → 4 档（巅峰）");
  CHECK(heat_level(1, 1.00f) == 4, "intensity=1 → 4 档（巅峰）");

  // 单调不减：intensity 升，档位只能持平或更高（严防阈值写反）。
  int prev = 0;
  bool monotonic = true;
  for (int i = 0; i <= 100; ++i) {
    const int lv = heat_level(1, static_cast<float>(i) / 100.0f);
    if (lv < prev) monotonic = false;
    prev = lv;
  }
  CHECK(monotonic, "档位随 intensity 单调不减");

  // compute_key_heat_style 的档位与 heat_level 同源。
  CHECK(compute_key_heat_style(0, 0.0f).level == 0, "style(count=0).level=0");
  CHECK(compute_key_heat_style(1, 1.0f).level == 4, "style(intensity=1).level=4");
}

void test_key_count_merge() {
  std::uint32_t counts[kVkCount] = {0};
  // 左 Shift：专用码 0xA0 与通用码 0x10 各记一部分，合并应相加。
  counts[0xA0] = 30;
  counts[0x10] = 5;
  const KeyDef* left_shift = find_key("Left Shift");
  CHECK(left_shift != nullptr, "布局里有左 Shift");
  CHECK(left_shift && key_count(*left_shift, counts) == 35, "左 Shift 合并 0xA0+0x10 = 35");

  // 单码键：只认它自己的那枚码。
  const KeyDef* a = find_key("Left Control");
  CHECK(a != nullptr, "布局里有左 Ctrl");
  counts[0xA2] = 7;
  CHECK(a && key_count(*a, counts) == 7, "左 Ctrl 只认 0xA2 = 7");

  // 越界码（小键盘回车 0x10D，>255）不命中任何桶 → 0（按 VK 计数的固有局限）。
  const KeyDef numpad_enter = {"Enter", "Numpad Enter", {0x10D, -1}, 1.0f};
  CHECK(key_count(numpad_enter, counts) == 0, "越界码 0x10D 恒为 0");

  // 全键盘总数 = 所有桶之和（不是按 KeyDef 合并后的和，合并只是展示口径）。
  counts[0x41] = 3;
  CHECK(total_keystrokes(counts) == 30 + 5 + 7 + 3, "total_keystrokes = 各桶之和");
}

void test_top_key() {
  std::uint32_t counts[kVkCount] = {0};
  // A=34，左 Shift 合并 = 34（0xA0）+ 1（0x10）= 35 → 最高频应是 Left Shift（合并后反超 A）。
  counts[0x41] = 34;  // A
  counts[0xA0] = 34;
  counts[0x10] = 1;
  TopKey t = top_key(counts);
  CHECK(t.found, "有按键时 found=true");
  CHECK(std::string(t.full_name) == "Left Shift", "最高频键 = Left Shift（合并后 35 > A 的 34）");
  CHECK(t.count == 35, "最高频键计数 = 35");

  // 清零后应没有最高频键。
  std::uint32_t empty[kVkCount] = {0};
  TopKey e = top_key(empty);
  CHECK(!e.found, "全 0 时 found=false");
  CHECK(e.count == 0, "全 0 时计数为 0");

  // 单纯最高单键：Space 最多时就报 Space。
  std::uint32_t c2[kVkCount] = {0};
  c2[0x20] = 500;  // Space
  c2[0x41] = 10;   // A
  TopKey t2 = top_key(c2);
  CHECK(std::string(t2.full_name) == "Spacebar", "Space 最多 → Spacebar");
  CHECK(t2.count == 500, "Space 计数 500");
}

void test_day_rollover() {
  CHECK(encode_day(2024, 1, 2) == 20240102, "encode_day 拼 YYYYMMDD");

  // 首次（stored=0）不清零，只初始化。
  CHECK(!should_clear_for_new_day(0, 20240102), "首次不触发清零");
  // 同一天不清零。
  CHECK(!should_clear_for_new_day(20240102, 20240102), "同一天不清零");
  // 跨天触发清零。
  CHECK(should_clear_for_new_day(20240102, 20240103), "跨天触发清零");
  CHECK(should_clear_for_new_day(20231231, 20240101), "跨年也没问题");
}

}  // namespace

int main() {
  test_heat_levels();
  test_key_count_merge();
  test_top_key();
  test_day_rollover();
  if (g_fail == 0) {
    std::printf("\nALL PASS\n");
    return 0;
  }
  std::printf("\n%d FAILED\n", g_fail);
  return 1;
}
