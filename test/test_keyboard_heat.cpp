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
//   5) 布局档位（104 / 87 / 68% / 60）：键簇裁剪与键宽单位必须同源 —— 单位写死 22 会让
//      87/68/60 档右侧留大片空白，标题文案不同源会出现「写着 87 键 TKL、画面还是 104」。
//      另外三条同样只有看图才发现：**落盘下标 0/1/2 不可重排**（旧 config.toml 里的档位选择
//      必须原样有效，新档只能追加为 3）、**段控显示顺序**按大小递减 104 → 87 → 68% → 60
//      （两套顺序不同源会让「点 68% 却跳到 60 档」），以及 **68% 配列每行 flex 必须对齐**
//      （第 1 行 15u、第 2~5 行 16u；行尾差一个单位在截图上就是参差不齐的右边缘）。
//   6) 键帽悬浮卡片落位：默认下方、下方越界才上翻、顶部行必须保持向下（否则卡片越过键盘
//      卡片顶边压住上方的图表区）、水平垂直都钳制在安全区内。这类越界只有鼠标停在特定键
//      上才看得出，因此必须单测。
#include <cstddef>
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

// 一行键帽的 flex 总和（68% 配列的行宽对齐断言用）：行尾差一个单位在截图上就是参差不齐
// 的右边缘与错位的右列，只有算总和才查得出来。
template <std::size_t N>
float row_flex(const KeyDef (&keys)[N]) {
  float sum = 0.0f;
  for (const auto& k : keys) sum += k.flex;
  return sum;
}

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

void test_layout_modes() {
  // 键簇裁剪：87 去掉小键盘、60 再去掉编辑/方向键（与 KeyboardHeatmap.tsx 的 layoutMode 同义）。
  CHECK(shows_numpad(Layout::Full104), "104 档画小键盘簇");
  CHECK(!shows_numpad(Layout::Tkl87), "87 档去掉小键盘簇");
  CHECK(!shows_numpad(Layout::Compact60), "60 档也不画小键盘簇");

  CHECK(shows_nav(Layout::Full104), "104 档画编辑/方向键簇");
  CHECK(shows_nav(Layout::Tkl87), "87 档保留编辑/方向键簇");
  CHECK(!shows_nav(Layout::Compact60), "60 档去掉编辑/方向键簇");

  // 68%（3.43.x，用户那把 SKYLOONG GK68HE）：无 F 行、无编辑簇、无小键盘；主键区每行 15u，
  // 行尾另有 1u 右列（del / pg up / pg dn），方向键在底行行尾、↑ 在第 4 行行尾 —— 整档 16u
  // 一个簇，不用 3u 倒 T 方向键簇（上一版按 65% 画的 3u 簇是错的形态）。
  CHECK(!shows_numpad(Layout::Compact68), "68% 档不画小键盘簇");
  CHECK(!shows_nav(Layout::Compact68), "68% 档没有编辑行簇（Ins/Home/PgUp 那两行）");
  CHECK(is_compact68(Layout::Compact68) && !is_compact68(Layout::Full104) &&
            !is_compact68(Layout::Compact60),
        "只有 68% 档走 k68Row1..k68Row5 那五行");
  CHECK(!shows_f_row(Layout::Compact68),
        "68% 档不画 F 行（F1..F12 在 Fn 层，主视图最上一行就是数字行）");
  CHECK(shows_f_row(Layout::Full104) && shows_f_row(Layout::Tkl87) &&
            shows_f_row(Layout::Compact60),
        "其余三档都画 F 行");
  CHECK(main_rows(Layout::Compact68) == 5, "68% 主键区 5 行（数字行起）");
  CHECK(main_rows(Layout::Full104) == 6, "104 主键区 6 行（F 行 + 5 行字母区）");

  // 键宽单位必须随档位收缩：写死 22 会让 87/68/60 档右侧留大片空白。
  CHECK(layout_units(Layout::Full104) == 22, "104 档 22 个单位");
  CHECK(layout_units(Layout::Tkl87) == 18, "87 档 18 个单位（15 主键 + 3 编辑）");
  CHECK(layout_units(Layout::Compact68) == 16, "68% 档 16 个单位（15 主键 + 1 行尾右列）");
  CHECK(layout_units(Layout::Compact60) == 15, "60 档 15 个单位（只有主键区）");
  CHECK(layout_clusters(Layout::Full104) == 3 && layout_clusters(Layout::Tkl87) == 2 &&
            layout_clusters(Layout::Compact68) == 1 && layout_clusters(Layout::Compact60) == 1,
        "簇数 104=3 / 87=2 / 68%=1（右列与方向键都在行内）/ 60=1");

  // 68% 的行几何：每行 flex 总和必须对齐（第 1 行 15u，第 2~5 行 16u）—— 差一个单位，
  // 截图里就是参差不齐的右边缘与错位的右列；第 1 行行尾那 1u 是旋钮（不是键，不留 flex）。
  CHECK(row_flex(k68Row1) == 15.0f, "68% 第 1 行 15u（esc 起、backspace 2u 收尾，行尾是旋钮）");
  CHECK(row_flex(k68Row2) == 16.0f, "68% 第 2 行 16u（tab 1.5 + 12 键 + \\ 1.5 + del）");
  CHECK(row_flex(k68Row3) == 16.0f, "68% 第 3 行 16u（caps 1.75 + 11 键 + enter 2.25 + pg up）");
  CHECK(row_flex(k68Row4) == 16.0f, "68% 第 4 行 16u（shift 2.25 + 10 键 + shift 1.75 + ↑ + pg dn）");
  CHECK(row_flex(k68Row5) == 16.0f, "68% 底行 16u（ctrl/win/alt + space 6.25 + alt/fn/ctrl + ← ↓ →）");

  // 右列与方向键的落位（照用户的配列图）：del / pg up / pg dn 各占第 2/3/4 行的行尾 1u，
  // 底行行尾是 ← ↓ →，↑ 在第 4 行行尾（正压着 ↓）。
  CHECK(std::string(k68Row2[std::size(k68Row2) - 1].label) == "Del", "68% 右列第 2 行是 del");
  CHECK(std::string(k68Row3[std::size(k68Row3) - 1].label) == "PgUp", "68% 右列第 3 行是 pg up");
  CHECK(std::string(k68Row4[std::size(k68Row4) - 1].label) == "PgDn", "68% 右列第 4 行是 pg dn");
  CHECK(std::string(k68Row4[std::size(k68Row4) - 2].label) == "↑", "68% 的 ↑ 在第 4 行行尾");
  CHECK(std::string(k68Row5[std::size(k68Row5) - 1].label) == "→" &&
            std::string(k68Row5[std::size(k68Row5) - 2].label) == "↓" &&
            std::string(k68Row5[std::size(k68Row5) - 3].label) == "←",
        "68% 底行行尾是 ← ↓ →");
  CHECK(std::string(k68Row1[0].label) == "Esc", "68% 第 1 行最左是 esc（占 `~ 的位置）");
  CHECK(std::string(k68Row1[std::size(k68Row1) - 1].label) == "Bksp", "68% 第 1 行行尾是 backspace");

  // esc 键帽合并两枚 VK：默认层 Esc（0x1B）+ Fn 层 `~（0xC0）。只挂 0xC0 会让天天按的 Esc
  // 永远是冷色；只挂 0x1B 则丢掉 Fn 层计数。Fn 键没有 VK（硬件层吃掉），恒 0 次。
  std::uint32_t esc_counts[kVkCount] = {};
  esc_counts[0x1B] = 7;
  esc_counts[0xC0] = 3;
  CHECK(key_count(k68Row1[0], esc_counts) == 10, "68% 的 esc 同时统计 0x1B 与 0xC0 两个桶");
  CHECK(k68Row5[5].vk[0] == -1 && k68Row5[5].vk[1] == -1, "68% 的 Fn 键没有 VK（硬件层吃掉）");
  CHECK(key_count(k68Row5[5], esc_counts) == 0, "Fn 键恒 0 次（不参与热力与最高频键）");
  // 方向键与 del/pg up/pg dn 复用标准 VK（0x25-0x28 / 0x2E / 0x21 / 0x22），与 104 的同一套桶。
  std::uint32_t nav_counts[kVkCount] = {};
  nav_counts[0x2E] = 2;
  nav_counts[0x21] = 3;
  nav_counts[0x22] = 4;
  nav_counts[0x26] = 5;
  CHECK(key_count(k68Row2[std::size(k68Row2) - 1], nav_counts) == 2, "68% 的 del 走 0x2E 桶");
  CHECK(key_count(k68Row3[std::size(k68Row3) - 1], nav_counts) == 3, "68% 的 pg up 走 0x21 桶");
  CHECK(key_count(k68Row4[std::size(k68Row4) - 1], nav_counts) == 4, "68% 的 pg dn 走 0x22 桶");
  CHECK(key_count(k68Row4[std::size(k68Row4) - 2], nav_counts) == 5, "68% 的 ↑ 走 0x26 桶");

  // 下标 ↔ 枚举（落盘与命令槽位按下标算），越界一律夹到 104。
  CHECK(layout_index(Layout::Full104) == 0 && layout_index(Layout::Tkl87) == 1 &&
            layout_index(Layout::Compact60) == 2,
        "档位下标与命令槽位同序");
  CHECK(layout_from_index(0) == Layout::Full104 && layout_from_index(1) == Layout::Tkl87 &&
            layout_from_index(2) == Layout::Compact60,
        "下标还原成档位");
  CHECK(layout_from_index(-1) == Layout::Full104 && layout_from_index(99) == Layout::Full104,
        "越界下标退 104");

  // 新增档必须**追加在末尾**（下标 3）：0/1/2 的含义重排会让旧配置里的档位整体错位。
  CHECK(layout_index(Layout::Compact68) == 3, "68% 追加为下标 3");
  CHECK(layout_from_index(3) == Layout::Compact68, "下标 3 → 68%");

  // 段控显示顺序：按键盘大小递减 104 → 87 → 68% → 60（与落盘下标不同序）。
  CHECK(kLayoutSegmentCount == 4, "段控四档");
  CHECK(layout_segment_index(Layout::Full104) == 0 && layout_segment_index(Layout::Tkl87) == 1 &&
            layout_segment_index(Layout::Compact68) == 2 &&
            layout_segment_index(Layout::Compact60) == 3,
        "68% 插在 87 与 60 之间（段控顺序按大小递减）");
  CHECK(layout_from_segment_index(2) == Layout::Compact68, "段控第 3 格是 68%");
  CHECK(layout_from_segment_index(99) == Layout::Full104, "段控越界退 104");

  // 落盘键往返：缺键 / 手改坏值都退 104，绝不因一个坏字符串让整块键盘消失。
  CHECK(std::string(layout_key(Layout::Full104)) == "104", "104 落盘键");
  CHECK(std::string(layout_key(Layout::Tkl87)) == "87", "87 落盘键");
  CHECK(std::string(layout_key(Layout::Compact60)) == "60", "60 落盘键");
  CHECK(std::string(layout_key(Layout::Compact68)) == "68", "68% 落盘键");
  CHECK(layout_from_key(layout_key(Layout::Tkl87)) == Layout::Tkl87, "87 往返一致");
  CHECK(layout_from_key(layout_key(Layout::Compact68)) == Layout::Compact68, "68% 往返一致");
  // 存量兼容：3.43.1 把这一档当 65% 落盘过，用户机器上的 "65" 必须继续认成 68%。
  CHECK(layout_from_key("65") == Layout::Compact68, "旧落盘值 \"65\" 仍映射到 68%（存量配置不失效）");
  CHECK(layout_from_key("3") == Layout::Compact68, "下标写法 3 也认成 68%");
  CHECK(layout_from_key("104") == Layout::Full104 && layout_from_key("87") == Layout::Tkl87 &&
            layout_from_key("60") == Layout::Compact60,
        "旧配置三档的含义不变");
  CHECK(layout_from_key("") == Layout::Full104, "缺键退 104");
  CHECK(layout_from_key("999") == Layout::Full104, "坏值退 104");

  // 标题文案与档位同源（「写着 87、画的是 104」这种错不允许存在）。
  CHECK(std::string(layout_title(Layout::Full104)) == "104 全键盘", "104 档标题");
  CHECK(std::string(layout_title(Layout::Tkl87)) == "87 键 TKL", "87 档标题");
  CHECK(std::string(layout_title(Layout::Compact68)) == "68% 布局", "68% 档标题");
  CHECK(std::string(layout_title(Layout::Compact60)) == "60 键主键区", "60 档标题");
}

void test_hour_slot() {
  // 小时槽下标：今日档折线的 24 个点，以及钩子回调写小时桶时的下标。
  CHECK(kHourCount == 24, "一天 24 个小时槽");
  CHECK(hour_slot(0) == 0 && hour_slot(12) == 12 && hour_slot(23) == 23, "合法小时原样返回");
  CHECK(hour_slot(-1) == 0 && hour_slot(-99) == 0, "负小时夹到 0（不写坏数组）");
  CHECK(hour_slot(24) == 23 && hour_slot(99) == 23, "越界小时夹到 23");
}

void test_keycap_tip_place() {
  // 安全区：卡片内边界 (0,0)-(400,300)，键帽 40×40，浮卡 120×62。
  const float sl = 0.0f, st = 0.0f, sr = 400.0f, sb = 300.0f;
  const float tw = 120.0f, th = 62.0f;

  // 1) 中间位置的键帽：默认挂在下方、水平居中于键帽。
  {
    const TipPoint pt = keycap_tip_place(180.0f, 150.0f, 40.0f, 40.0f, tw, th, sl, st, sr, sb);
    CHECK(pt.y == 150.0f + 40.0f + 6.0f, "默认落在键帽下方 6px");
    CHECK(pt.x == 180.0f + (40.0f - tw) / 2.0f, "水平以键帽为中心");
  }

  // 2) 底部行的键帽：下方放不下 → 翻到键帽上方。
  {
    const TipPoint pt = keycap_tip_place(180.0f, 250.0f, 40.0f, 40.0f, tw, th, sl, st, sr, sb);
    CHECK(pt.y == 250.0f - 6.0f - th, "下方越界时翻到键帽上方");
    CHECK(pt.y >= st && pt.y + th <= sb, "翻转后仍完整落在安全区内");
  }

  // 3) 顶部行的键帽：下方放不下、上方也放不下（顶到卡片上边界）→ **保持向下**
  //    （顶部行向下翻转），宁可盖住下一行键帽，也不越过卡片顶边压住上方的图表区。
  {
    const TipPoint pt =
        keycap_tip_place(180.0f, 4.0f, 40.0f, 40.0f, tw, th, sl, st, sr, 100.0f);
    CHECK(pt.y >= 4.0f, "顶部行不向上翻（不越过键帽顶边）");
    CHECK(pt.y + th <= 100.0f, "且被钳回安全区内（不越下边界）");
  }
  {
    const TipPoint pt = keycap_tip_place(180.0f, 4.0f, 40.0f, 40.0f, tw, th, sl, st, sr, sb);
    CHECK(pt.y == 4.0f + 40.0f + 6.0f, "安全区够高时顶部行就贴在键帽下方");
  }

  // 4) 最左侧 / 最右侧的键帽：水平钳制在安全区内（浮卡不越出卡片被裁掉）。
  {
    const TipPoint left = keycap_tip_place(0.0f, 150.0f, 40.0f, 40.0f, tw, th, sl, st, sr, sb);
    CHECK(left.x >= sl, "最左侧键帽的浮卡不越左边界");
    const TipPoint right =
        keycap_tip_place(360.0f, 150.0f, 40.0f, 40.0f, tw, th, sl, st, sr, sb);
    CHECK(right.x + tw <= sr, "最右侧键帽的浮卡不越右边界");
  }

  // 5) 浮卡比可用区域还高：贴顶返回，仍落在安全区内（不做无限上翻）。
  {
    const TipPoint pt = keycap_tip_place(180.0f, 10.0f, 40.0f, 40.0f, tw, 400.0f, sl, st, sr, sb);
    CHECK(pt.y == st, "浮卡过高时贴顶而不是跑到负坐标");
  }

  // 6) 任意位置都不越界（批量扫一遍，防止某条分支漏了钳制）。
  bool inside = true;
  for (float ky = 0.0f; ky <= 260.0f; ky += 20.0f) {
    for (float kx = 0.0f; kx <= 360.0f; kx += 40.0f) {
      const TipPoint pt = keycap_tip_place(kx, ky, 40.0f, 40.0f, tw, th, sl, st, sr, sb);
      if (pt.x < sl || pt.x + tw > sr || pt.y < st || pt.y + th > sb) inside = false;
    }
  }
  CHECK(inside, "全盘扫描：浮卡恒落在安全区内");
}

}  // namespace

int main() {
  test_heat_levels();
  test_key_count_merge();
  test_top_key();
  test_day_rollover();
  test_layout_modes();
  test_hour_slot();
  test_keycap_tip_place();
  if (g_fail == 0) {
    std::printf("\nALL PASS\n");
    return 0;
  }
  std::printf("\n%d FAILED\n", g_fail);
  return 1;
}
