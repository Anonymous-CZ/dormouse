// 单元测试：长截图拼接算法的纯逻辑（screenshot/stitch.h）。
// 该头刻意不 include <windows.h>，也不碰 GDI —— 拼接算法在离屏截图与无硬件机器上
// 根本看不出来（错位/重复/丢行要到用户手里才知道），所以必须能独立链接验证。
//
// 覆盖点：初始化上限与分块、首帧入画布、静止帧去重、滚动拼接的连续性与定位精度、
// 页脚扣留与结束补全、滚太快 lost、画布到顶。
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "screenshot/stitch.h"

namespace {

int g_fail = 0;

#define CHECK(cond, name)                                                     \
  do {                                                                        \
    if (cond) {                                                               \
      std::fprintf(stderr, "[PASS] %s\n", name);                              \
    } else {                                                                  \
      std::fprintf(stderr, "[FAIL] %s\n", name);                              \
      ++g_fail;                                                               \
    }                                                                         \
  } while (0)

namespace st = screenshot::stitch;

// 确定性「页面」：w×page_h 行，每行像素由行号与列号混合生成，行内容唯一且稳定。
// 唯一行内容是投票定位的前提（行哈希泛滥时 place() 无法区分位置）。
struct Page {
  int w = 0;
  int page_h = 0;  // 页面总行数（远大于选区高度）
  int H = 0;       // 选区高度（帧的行数）
  std::vector<uint32_t> px;

  Page(int w_, int page_h_, int H_) : w(w_), page_h(page_h_), H(H_),
      px(static_cast<std::size_t>(w_) * page_h_) {
    for (int y = 0; y < page_h; ++y) {
      for (int x = 0; x < w; ++x) {
        uint64_t v = 0x9E3779B97F4A7C15ull;
        v = (v ^ (static_cast<uint64_t>(y) * 0x100000001B3ull)) * 0xFF51AFD7ED558CCDull;
        v = (v ^ (static_cast<uint64_t>(x) * 0x100000001B3ull + 7)) * 0xC4CEB9FE1A85EC53ull;
        px[static_cast<std::size_t>(y) * w + x] = static_cast<uint32_t>(v >> 32);
      }
    }
  }

  // 滚动 d 行后的选区内容（帧，w×H）：第 y 行 = 页面第 y+d 行。
  std::vector<uint32_t> frame(int d) const {
    std::vector<uint32_t> out(static_cast<std::size_t>(w) * H);
    for (int y = 0; y < H; ++y) {
      const uint32_t* src = px.data() + static_cast<std::size_t>(y + d) * w;
      std::copy(src, src + w, out.data() + static_cast<std::size_t>(y) * w);
    }
    return out;
  }
};

// 带固定页脚的页面：选区底部 foot 行是「钉在视口底部」的页脚（滚动时不移动，
// 内容为页面最底部 foot 行的样子），其余行随页面滚动。
struct FooterPage {
  int w = 0;
  int page_h = 0;  // 页面总行数
  int H = 0;       // 选区高度（帧的行数）
  int foot = 0;
  std::vector<uint32_t> px;

  FooterPage(int w_, int page_h_, int H_, int foot_) : w(w_), page_h(page_h_), H(H_), foot(foot_),
      px(static_cast<std::size_t>(w_) * page_h_) {
    for (int y = 0; y < page_h; ++y) {
      for (int x = 0; x < w; ++x) {
        uint64_t v = 0x9E3779B97F4A7C15ull;
        v = (v ^ (static_cast<uint64_t>(y) * 0x100000001B3ull)) * 0xFF51AFD7ED558CCDull;
        v = (v ^ (static_cast<uint64_t>(x) * 0x100000001B3ull + 7)) * 0xC4CEB9FE1A85EC53ull;
        px[static_cast<std::size_t>(y) * w + x] = static_cast<uint32_t>(v >> 32);
      }
    }
    // 页脚内容：页面最底部 foot 行的样子（用固定种子重写，与行号无关）。
    for (int y = page_h - foot; y < page_h; ++y) {
      for (int x = 0; x < w; ++x) {
        uint64_t v = (0xDEADBEEFCAFEBABEull ^ (static_cast<uint64_t>(x) * 31)) * 0x2545F4914F6CDD1Dull;
        px[static_cast<std::size_t>(y) * w + x] = static_cast<uint32_t>(v >> 32) | 0xFF000000u;
      }
    }
  }

  // 滚动 d 行后的选区内容（w×H）：正文 = 页面 [d, d+H-foot)，底部 foot 行 = 页脚（不随页面移动）。
  std::vector<uint32_t> frame(int d) const {
    std::vector<uint32_t> out(static_cast<std::size_t>(w) * H);
    for (int y = 0; y < H - foot; ++y) {
      const uint32_t* src = px.data() + static_cast<std::size_t>(y + d) * w;
      std::copy(src, src + w, out.data() + static_cast<std::size_t>(y) * w);
    }
    for (int y = H - foot; y < H; ++y) {
      const uint32_t* src = px.data() + static_cast<std::size_t>(page_h - foot) * w;
      std::copy(src, src + w, out.data() + static_cast<std::size_t>(y) * w);
    }
    return out;
  }
};

// ───────────────────────── 初始化 ─────────────────────────

void test_start() {
  st::State s;
  CHECK(st::start(s, 200, 100), "合法选区初始化成功");
  CHECK(s.max_rows == std::max(std::min(st::kMaxRows, st::kMaxPixels / 200), 200),
        "max_rows = min(32000, 4000万/宽)，且至少 2 倍选区高");
  CHECK(s.x0 == 200 / 16, "左边距 = w/16（滚动条排除区）");
  CHECK(s.sw == std::max((200 - 2 * s.x0) / st::kStrips, 1), "条宽按 8 等分");
  CHECK((s.canvas.size() == static_cast<std::size_t>(s.max_rows) * 200), "画布按 max_rows 预分配");
  CHECK((s.chash.size() == static_cast<std::size_t>(s.max_rows) * st::kStrips), "画布哈希表按 max_rows 预分配");

  CHECK(!st::start(s, 16, 100), "过窄选区被拒绝（长截图没意义）");
  CHECK(!st::start(s, 100, 16), "过矮选区被拒绝");
}

// ───────────────────────── 哈希 ─────────────────────────

void test_strip_hash() {
  uint32_t a[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  const uint32_t h1 = st::strip_hash(a, 8);
  const uint32_t h2 = st::strip_hash(a, 8);
  CHECK(h1 == h2, "同一输入哈希稳定（帧重抓不会漂移）");
  CHECK(h1 != 0, "哈希永不为 0（0 是槽表的空闲标记）");

  uint32_t b[8] = {1, 2, 3, 4, 5, 6, 7, 9};
  CHECK(st::strip_hash(b, 8) != h1, "末位像素变化即改变哈希");
}

// ───────────────────────── 首帧 / 去重 ─────────────────────────

void test_first_frame_and_dedup() {
  st::State s;
  st::start(s, 64, 48);
  Page p(64, 400, 48);

  const std::vector<uint32_t> f0 = p.frame(0);
  CHECK(st::stitch_frame(s, f0.data()), "第一帧入画布");
  CHECK(s.rows == 48, "画布 = 选区高");
  CHECK(std::equal(f0.begin(), f0.end(), s.canvas.begin()), "画布像素 = 第一帧");

  CHECK(!st::stitch_frame(s, f0.data()), "静止帧整帧跳过（页面没动）");
  CHECK(s.rows == 48, "去重不改变画布");
  CHECK(!s.lost, "静止帧不触发 lost");
}

// ───────────────────────── 滚动拼接 ─────────────────────────

void test_scroll_stitch() {
  const int W = 64, H = 48;
  st::State s;
  st::start(s, W, H);
  Page p(W, 400, H); // 页面 400 行，选区 H 行

  const std::vector<uint32_t> f0 = p.frame(0);
  st::stitch_frame(s, f0.data());
  CHECK(s.rows == H, "首帧入画布");

  // 逐帧滚动 8 行：画布应连续增长，长图 = 页面内容无缝拼接。
  int d = 8;
  while (d < 200) {
    const std::vector<uint32_t> f = p.frame(d);
    const std::string label = "滚动帧定位成功（" + std::to_string(d) + " 行）";
    CHECK(st::stitch_frame(s, f.data()), label.c_str());
    CHECK(!s.lost, "滚动帧不丢");
    d += 8;
  }
  // 画布 = 首帧 H 行 + 每帧前进 8 行追加 8 行：rows == H + 末帧滚动值。
  // （循环条件 d < 200 使 d 停在 200，末帧滚动值是 192。）
  const int last_d = d - 8;
  CHECK(s.rows == H + last_d, "画布行数 = 首帧 + 滚过的行数（无重复无丢行）");
  CHECK(s.pos + H == s.rows, "帧底与画布底对齐（页脚未扣留时）");
  // 长图内容 = 页面 0..d 行连续。
  bool seamless = true;
  for (int y = 0; y < s.rows; ++y) {
    const uint32_t* expect = p.px.data() + static_cast<std::size_t>(y) * W;
    const uint32_t* got = s.canvas.data() + static_cast<std::size_t>(y) * W;
    for (int x = 0; x < W; ++x) {
      if (expect[x] != got[x]) {
        seamless = false;
        break;
      }
    }
    if (!seamless) break;
  }
  CHECK(seamless, "长图与页面逐行一致（错位/重复/丢行都会在这里暴露）");
}

// ───────────────────────── 页脚扣留 ─────────────────────────

void test_footer_hold() {
  const int W = 64, H = 48, FOOT = 8;
  st::State s;
  st::start(s, W, H);
  FooterPage p(W, 400, H, FOOT);

  st::stitch_frame(s, p.frame(0).data());
  CHECK(s.rows == H, "首帧入画布");

  // 滚动 8 行：页脚（底部 8 行）不随页面移动，应被扣住不追加。
  // 选区高 48 里底部 8 行是固定页脚，正文只有 40 行：滚 8 行后正文新内容
  // 还没滚进选区（帧正文 = 页面 [8,48)，画布已有），画布不增长。
  st::stitch_frame(s, p.frame(8).data());
  CHECK(s.rows == H, "页脚扣留：正文没进新内容时画布不增长");
  CHECK(s.pos == 8, "帧顶前进 8 行");

  st::stitch_frame(s, p.frame(16).data());
  CHECK(s.rows == H + 16 - FOOT, "继续滚动继续只追加正文");

  // 结束：补上扣住的页脚。
  st::stitch_finish(s);
  CHECK(s.rows == H + 16, "stitch_finish 补上页脚（画布完整）");
}

// ───────────────────────── lost ─────────────────────────

void test_lost() {
  const int W = 64, H = 48;
  st::State s;
  st::start(s, W, H);
  Page p(W, 400, H);
  st::stitch_frame(s, p.frame(0).data());
  const int rows_before = s.rows;

  // 页面跳变（与画布毫无重叠的帧）：投票不明确 → lost，画布不变。
  // stitch_frame 对 lost 帧返回 true（已处理、丢弃），只有「与上一帧完全相同」
  // 的去重帧才返回 false —— 别把两者混为一谈。
  std::vector<uint32_t> alien(static_cast<std::size_t>(W) * H, 0xDEADBEEFu);
  st::stitch_frame(s, alien.data());
  CHECK(s.lost, "跳变帧 lost 状态置位（提示用户回滚）");
  CHECK(s.rows == rows_before, "lost 帧不改动画布");

  // 回滚到原页面：lost 复位，继续拼接。
  st::stitch_frame(s, p.frame(0).data());
  CHECK(!s.lost, "回到原页面后 lost 复位");
  st::stitch_frame(s, p.frame(8).data());
  CHECK(!s.lost, "恢复滚动后继续拼接");
}

// 丢帧后的全画布重定位（3.33.6）：过冲之后用户只往回滚一点点，落点已经在 pos±h 的窗口
// 之外 —— 这一帧必须能直接接上，而不是逼用户一路滚回原来的位置。防的症状是：
// 用户滚快了以后往回滚，画面还在动但长图再也不增长，只能放弃重来。
void test_relocate_after_lost() {
  const int W = 64, H = 48;
  st::State s;
  st::start(s, W, H);
  Page p(W, 400, H);
  st::stitch_frame(s, p.frame(0).data());

  // 先正常滚到 160 行左右，画布 0..208，pos 约在 160。
  for (int d = 8; d <= 160; d += 8) {
    st::stitch_frame(s, p.frame(d).data());
  }
  CHECK(!s.lost, "前置：正常滚动定位");
  const int rows_before = s.rows;

  // 跳到一个与画布毫无重叠的帧：lost。
  std::vector<uint32_t> alien(static_cast<std::size_t>(W) * H, 0xDEADBEEFu);
  st::stitch_frame(s, alien.data());
  CHECK(s.lost, "跳变帧 lost");

  // 回到页面的**开头**（距 pos 约 160 行，远超 ±48 的窗口）：全画布重定位应接上。
  st::stitch_frame(s, p.frame(0).data());
  CHECK(!s.lost, "往回滚超过一屏仍能重新定位（全画布搜索）");
  CHECK(s.rows == rows_before, "重定位只挪视口，画布不变");
  CHECK(s.pos == 0, "视口挪回帧顶所在行");

  // 滚回旧视口位置：落在画布内部，只挪视口、不追加（内容早就拍过了）。
  st::stitch_frame(s, p.frame(160).data());
  CHECK(!s.lost, "往回滚到旧视口也能接上（同样是全画布搜索）");
  CHECK(s.rows == rows_before, "画布内定位不追加");

  // 再越过画布末尾：从末尾继续增长，内容仍然连续。
  st::stitch_frame(s, p.frame(176).data());
  CHECK(!s.lost, "重定位后继续拼接");
  CHECK(s.rows == rows_before + 16, "越过末尾后继续追加（不重复）");
  bool seamless = true;
  for (int y = 0; y < s.rows; ++y) {
    const uint32_t* expect = p.px.data() + static_cast<std::size_t>(y) * W;
    const uint32_t* got = s.canvas.data() + static_cast<std::size_t>(y) * W;
    for (int x = 0; x < W; ++x) seamless = seamless && expect[x] == got[x];
  }
  CHECK(seamless, "重定位后长图依旧连续（无重复无错位）");
}

// ───────────────────────── 上限 ─────────────────────────

void test_max_rows() {
  const int W = 64, H = 32;
  st::State s;
  st::start(s, W, H);
  CHECK(s.max_rows == std::max(std::min(st::kMaxRows, st::kMaxPixels / W), 2 * H),
        "max_rows = min(32000, 4000万/宽) 且至少 2 倍选区高");
  Page p(W, 100000, H);

  st::stitch_frame(s, p.frame(0).data());
  // 每帧滚动 H/2 行：真实长截图里用户一帧不会滚过一屏（帧与画布必须重叠，
  // 否则 place() 无从投起 —— 这正是 lost 的成因）。
  int d = 0;
  const int step = H / 2;
  while (!s.full && d < 100000) {
    st::stitch_frame(s, p.frame(d + step).data());
    d += step;
  }
  CHECK(s.full, "画布到顶");
  CHECK(s.rows == s.max_rows, "rows 封顶在 max_rows");
  CHECK(s.rows <= st::kMaxRows, "不超过全局行数上限");
}

}  // namespace

int main() {
  auto run = [](const char* name, void (*fn)()) {
    std::fprintf(stderr, "--> %s\n", name);
    fn();
    std::fprintf(stderr, "<-- %s done\n", name);
  };
  run("test_start", test_start);
  run("test_strip_hash", test_strip_hash);
  run("test_first_frame_and_dedup", test_first_frame_and_dedup);
  run("test_scroll_stitch", test_scroll_stitch);
  run("test_footer_hold", test_footer_hold);
  run("test_lost", test_lost);
  run("test_relocate_after_lost", test_relocate_after_lost);
  run("test_max_rows", test_max_rows);

  if (g_fail != 0) {
    std::fprintf(stderr, "\n%d check(s) FAILED\n", g_fail);
    return 1;
  }
  std::fprintf(stderr, "\nall checks passed\n");
  return 0;
}
