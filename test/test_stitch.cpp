// 单元测试：长截图拼接算法的纯逻辑（screenshot/stitch.h）。
// 该头刻意不 include <windows.h>，也不碰 GDI —— 拼接算法在离屏截图与无硬件机器上
// 根本看不出来（错位/重复/丢行要到用户手里才知道），所以必须能独立链接验证。
//
// 覆盖点：初始化上限与分块、首帧入画布、静止帧去重、滚动拼接的连续性与定位精度、
// 页脚扣留与结束补全、滚太快 lost、画布到顶；
// 3.34.0 起补：顶部固定区（sticky 表头）检测与「表头只出现一次」、
// 左右侧栏继承（边距列统一成首行且不影响定位）。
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
  CHECK(s.canvas.empty(), "start() 不再按 max_rows 预分配画布（3.40.10 按需增长）");
  CHECK(s.last_frame.capacity() == 0, "start() 延迟分配最近帧缓冲（首次入帧前不清零 w*h）");
  CHECK((s.chash.size() == static_cast<std::size_t>(s.max_rows) * st::kStrips), "画布哈希表按 max_rows 预分配");
  CHECK(st::output_rows(s) == 0, "尚未入帧时只读输出高度为 0");
  st::stitch_finish(s);
  CHECK(s.rows == 0, "尚未入帧时 stitch_finish 不补零行");

  CHECK(!st::start(s, 16, 100), "过窄选区被拒绝（长截图没意义）");
  CHECK(!st::start(s, 100, 16), "过矮选区被拒绝");
}

// 长截图内存峰值（3.40.10）：原来 start() 直接 assign(max_rows * w)，1920 宽时一上来
// 就提交 4000 万像素（160MB）。改成按行分块增长后，前几屏只占已用行数的那部分内存，
// 而且每次扩容后画布都必须覆盖已提交的 rows（否则 append 会越界写）。
void test_canvas_grows_on_demand() {
  const int W = 64, H = 32;
  st::State s;
  st::start(s, W, H);
  CHECK(s.canvas.empty(), "start 后画布为空");
  Page p(W, 100000, H);
  st::stitch_frame(s, p.frame(0).data());
  CHECK(s.rows == H, "首帧提交 h 行");
  CHECK(s.canvas.size() >= static_cast<std::size_t>(s.rows) * W, "首帧后画布覆盖已提交行");
  CHECK(s.canvas.size() < static_cast<std::size_t>(s.max_rows) * W,
        "首帧后画布远小于 max_rows 上限");
  const std::size_t first_size = s.canvas.size();
  int d = 0;
  for (int i = 0; i < 6; ++i) {
    d += H / 2;
    st::stitch_frame(s, p.frame(d).data());
  }
  CHECK(s.rows > 64, "连续滚动后 rows 超过初始容量");
  CHECK(s.canvas.size() >= static_cast<std::size_t>(s.rows) * W,
        "扩容后画布覆盖已提交行（不能越界写）");
  CHECK(s.canvas.size() > first_size, "滚动增长会触发画布扩容");
  CHECK(s.canvas.size() < static_cast<std::size_t>(s.max_rows) * W,
        "少量滚动仍不按 max_rows 上限分配");
}

// 防止画布封顶时 vector 额外放大 capacity、搬移旧像素造成双份峰值。
// 使用 1920 宽的真实上限，并检查跨 64 行块边界的读写和最终图像逐像素一致。
void test_canvas_blocks_keep_addresses_and_limit() {
  const int W = 1920, H = 1080;
  st::State s;
  st::start(s, W, H);
  CHECK(st::ensure_canvas_rows(s, 1), "首行分配成功");
  uint32_t* first = s.canvas.row_data(0);
  first[0] = 0x12345678;
  for (int rows = H; rows < s.max_rows; rows += H) {
    CHECK(st::ensure_canvas_rows(s, rows), "分块扩容成功");
    CHECK(s.canvas.row_data(0) == first && first[0] == 0x12345678,
          "扩容不迁移旧像素或破坏原内容");
    CHECK(s.canvas.capacity() <= static_cast<std::size_t>(s.max_rows) * W,
          "实际容量不能被 STL 几何增长放大到上限之外");
    CHECK(s.canvas.capacity() < static_cast<std::size_t>(rows + 64) * W,
          "只多分配不足一块，不能按整张画布翻倍");
  }
  CHECK(st::ensure_canvas_rows(s, s.max_rows), "最后一块扩到精确上限");
  CHECK(s.canvas.capacity() == static_cast<std::size_t>(s.max_rows) * W,
        "不整除块高时最后一块也不能超过像素上限");
  CHECK(!st::ensure_canvas_rows(s, s.max_rows + 1), "超限请求被拒绝");

  std::vector<uint32_t> source(static_cast<std::size_t>(130) * W);
  for (std::size_t i = 0; i < source.size(); ++i) source[i] = static_cast<uint32_t>(i + 1);
  s.canvas.write_rows(0, source.data(), 130);
  std::vector<uint32_t> copied(source.size());
  s.canvas.copy_rows_to(copied.data(), 130);
  CHECK(copied == source, "跨两个块边界的输出逐像素保持一致");
  std::vector<uint32_t> appended;
  appended.reserve(source.size());
  s.canvas.append_rows_to(appended, 130);
  CHECK(appended == source, "直接追加到输出 vector 与 copy_rows_to 逐像素一致");
  s.canvas.write_rows(63, source.data(), 65);
  CHECK(std::equal(source.begin(), source.begin() + W, s.canvas.row_data(63)),
        "非块起点写入保持正确");
  CHECK(std::equal(source.begin() + 64 * W, source.begin() + 65 * W, s.canvas.row_data(127)),
        "跨块写入末行保持正确");
  st::free_all(s);
  CHECK(s.canvas.capacity() == 0 && s.last_frame.capacity() == 0,
        "结束会话释放画布和最近一帧，不能把截图内存带回托盘");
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
  std::vector<uint32_t> copied(f0.size());
  s.canvas.copy_rows_to(copied.data(), s.rows);
  CHECK(copied == f0, "画布像素 = 第一帧");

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
    const uint32_t* got = s.canvas.row_data(y);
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
  CHECK(st::output_rows(s) == H + 16, "只读输出高度包含扣住的页脚（另存为预检用）");

  // 结束：补上扣住的页脚。
  st::stitch_finish(s);
  CHECK(s.rows == H + 16, "stitch_finish 补上页脚（画布完整）");
  CHECK(st::output_rows(s) == s.rows, "页脚并入后只读输出高度不再重复加尾");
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
  CHECK(st::output_rows(s) == rows_before, "lost 帧不补尾（只读输出高度等于画布行数）");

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
    const uint32_t* got = s.canvas.row_data(y);
    for (int x = 0; x < W; ++x) seamless = seamless && expect[x] == got[x];
  }
  CHECK(seamless, "重定位后长图依旧连续（无重复无错位）");
}

// ───────────────────────── 顶部固定区（sticky 表头） ─────────────────────────

// 带固定表头的页面：顶部 head 行钉在视口顶部（滚动时不移动），其余行随页面滚动。
// 防的症状：滚动一屏时表头被当成正文追加，长图中间多出一截表头副本；
// 以及 lost 之后表头参与投票，把视口拉回画布顶部，后面的正文再也接不上。
struct StickyPage {
  int w = 0;
  int page_h = 0;  // 页面总行数
  int H = 0;       // 选区高度（帧的行数）
  int head = 0;    // 固定表头行数
  std::vector<uint32_t> px;   // 正文页：每行内容唯一
  std::vector<uint32_t> bar;  // 表头：固定内容（与正文任何一行都不同）

  StickyPage(int w_, int page_h_, int H_, int head_) : w(w_), page_h(page_h_), H(H_), head(head_),
      px(static_cast<std::size_t>(w_) * page_h_), bar(static_cast<std::size_t>(w_) * head_) {
    for (int y = 0; y < page_h; ++y) {
      for (int x = 0; x < w; ++x) {
        uint64_t v = 0x9E3779B97F4A7C15ull;
        v = (v ^ (static_cast<uint64_t>(y) * 0x100000001B3ull)) * 0xFF51AFD7ED558CCDull;
        v = (v ^ (static_cast<uint64_t>(x) * 0x100000001B3ull + 7)) * 0xC4CEB9FE1A85EC53ull;
        px[static_cast<std::size_t>(y) * w + x] = static_cast<uint32_t>(v >> 32);
      }
    }
    for (int y = 0; y < head; ++y) {
      for (int x = 0; x < w; ++x) {
        uint64_t v = (0x5A5A5A5A12345678ull ^ (static_cast<uint64_t>(y) * 0x9E3779B1ull)) *
                     0xD6E8FEB86659FD93ull;
        v ^= static_cast<uint64_t>(x) * 0x2545F4914F6CDD1Dull;
        bar[static_cast<std::size_t>(y) * w + x] = static_cast<uint32_t>(v >> 32) | 0xFF000000u;
      }
    }
  }

  // 滚动 d 行后的选区：顶部 head 行 = 表头，其余 = 页面 [d, d+H-head)。
  std::vector<uint32_t> frame(int d) const {
    std::vector<uint32_t> out(static_cast<std::size_t>(w) * H);
    for (int y = 0; y < head; ++y) {
      const uint32_t* src = bar.data() + static_cast<std::size_t>(y) * w;
      std::copy(src, src + w, out.data() + static_cast<std::size_t>(y) * w);
    }
    for (int y = head; y < H; ++y) {
      const uint32_t* src = px.data() + static_cast<std::size_t>(d + y - head) * w;
      std::copy(src, src + w, out.data() + static_cast<std::size_t>(y) * w);
    }
    return out;
  }
};

void test_sticky_header() {
  const int W = 64, H = 96, HEAD = 8;
  st::State s;
  st::start(s, W, H);
  StickyPage p(W, 600, H, HEAD);

  st::stitch_frame(s, p.frame(0).data());
  CHECK(s.rows == H, "首帧整帧入画布（表头只在长图顶部出现一次）");

  for (int d = 8; d <= 240; d += 8) {
    st::stitch_frame(s, p.frame(d).data());
  }
  CHECK(!s.lost, "带固定表头连续滚动不丢帧");
  CHECK(s.head == HEAD, "帧顶与画布顶一致的 HEAD 行被认成固定区");
  CHECK(s.rows == H + 240, "画布行数 = 首帧 + 滚过的行数（表头没有重复追加）");
  CHECK(s.pos == 240, "帧顶定位到画布第 240 行");

  // 表头只出现在画布顶部：其余任何一行都不得与表头某行完全相同。
  bool dup = false;
  for (int y = HEAD; y < s.rows && !dup; ++y) {
    const uint32_t* row = s.canvas.row_data(y);
    for (int b = 0; b < HEAD && !dup; ++b) {
      const uint32_t* bar = p.bar.data() + static_cast<std::size_t>(b) * W;
      dup = std::equal(row, row + W, bar);
    }
  }
  CHECK(!dup, "画布中除顶部外不再出现表头（防「长图中间多一截表头」）");

  bool seamless = true;
  for (int y = HEAD; y < s.rows; ++y) {
    const uint32_t* expect = p.px.data() + static_cast<std::size_t>(y - HEAD) * W;
    const uint32_t* got = s.canvas.row_data(y);
    for (int x = 0; x < W; ++x) seamless = seamless && expect[x] == got[x];
  }
  CHECK(seamless, "表头以下的正文与页面逐行一致（无重复、无错位）");
}

// 关闭开关（设置页默认开启，但用户可能关掉）后：不排除任何行，正常滚动仍应连续。
// 这条是回归保护 —— 顶部固定区检测不能改变「页面没有固定区」时的既有行为。
void test_sticky_off_keeps_plain_scroll() {
  const int W = 64, H = 96, HEAD = 8;
  st::State s;
  st::start(s, W, H);
  s.sticky_top = false;
  StickyPage p(W, 600, H, HEAD);

  st::stitch_frame(s, p.frame(0).data());
  for (int d = 8; d <= 240; d += 8) {
    st::stitch_frame(s, p.frame(d).data());
  }
  CHECK(s.head == 0, "关闭检测后不记录固定区行数");
  CHECK(!s.lost, "关闭检测后仍能正常定位（表头靠与上一帧相同被去重）");
  CHECK(s.rows == H + 240, "关闭检测后画布行数不变");
}

// 检测边界：太短的相同行（页面顶部静态 2~3 行）不能当固定区 —— 误判会让这几行
// 不参与定位，本来能接上的帧变成 lost。
void test_top_fixed_detect() {
  const int W = 64, H = 96;
  {
    st::State s;
    st::start(s, W, H);
    Page p(W, 600, H);
    st::stitch_frame(s, p.frame(0).data());
    st::stitch_frame(s, p.frame(8).data());
    CHECK(s.head == 0, "普通页面（帧顶随滚动变化）不误判为固定区");
  }
  {
    st::State s;
    st::start(s, W, H);
    StickyPage p(W, 600, H, 3);
    st::stitch_frame(s, p.frame(0).data());
    st::stitch_frame(s, p.frame(8).data());
    CHECK(s.head == 0, "固定区不足 4 行时不认");
  }
  {
    st::State s;
    st::start(s, W, H);
    s.sticky_top = false;
    StickyPage p(W, 600, H, 8);
    st::stitch_frame(s, p.frame(0).data());
    st::stitch_frame(s, p.frame(8).data());
    CHECK(s.head == 0, "开关关闭时一律不认固定区");
  }
}

// ───────────────────────── 左右侧栏继承 ─────────────────────────

// 边距列（x0 = w/16）随滚动变化 —— 真实页面里侧栏会高亮当前章节 / 有独立滚动位置。
// 继承开启后每一行的边距列都要统一成画布首行；关闭时保持每帧自己的样子（对照）。
struct SidePage {
  int w = 0;
  int page_h = 0;
  int H = 0;
  int x0 = 0;
  std::vector<uint32_t> px;

  SidePage(int w_, int page_h_, int H_) : w(w_), page_h(page_h_), H(H_), x0(w_ / 16),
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

  std::vector<uint32_t> frame(int d) const {
    std::vector<uint32_t> out(static_cast<std::size_t>(w) * H);
    for (int y = 0; y < H; ++y) {
      const uint32_t* src = px.data() + static_cast<std::size_t>(y + d) * w;
      std::copy(src, src + w, out.data() + static_cast<std::size_t>(y) * w);
    }
    // 边距列随帧变化（侧栏高亮 / 独立滚动）：每帧都不一样，且与首帧不同。
    for (int y = 0; y < H; ++y) {
      uint32_t* row = out.data() + static_cast<std::size_t>(y) * w;
      for (int x = 0; x < x0; ++x) {
        row[x] = 0xFF000000u | static_cast<uint32_t>((d * 7 + y) & 0xFF);
        row[w - 1 - x] = 0xFF000000u | static_cast<uint32_t>((d * 13 + y) & 0xFF);
      }
    }
    return out;
  }
};

void test_side_fixed() {
  const int W = 64, H = 48;
  SidePage p(W, 400, H);

  st::State s;
  st::start(s, W, H);
  s.side_fixed = true;
  st::stitch_frame(s, p.frame(0).data());
  for (int d = 8; d <= 64; d += 8) st::stitch_frame(s, p.frame(d).data());
  CHECK(!s.lost, "侧栏像素变化不影响定位（边距列不在哈希采样范围）");
  CHECK(s.rows == H + 64, "侧栏继承不改变画布行数");

  bool same_sides = true;
  const uint32_t* top = s.canvas.row_data(0);
  for (int y = 1; y < s.rows; ++y) {
    const uint32_t* row = s.canvas.row_data(y);
    for (int x = 0; x < s.x0; ++x) {
      same_sides = same_sides && row[x] == top[x] && row[W - 1 - x] == top[W - 1 - x];
    }
  }
  CHECK(same_sides, "开启侧栏继承：每行边距列与画布首行一致（侧栏高亮不污染长图）");

  st::State off;
  st::start(off, W, H);
  off.side_fixed = false;
  st::stitch_frame(off, p.frame(0).data());
  for (int d = 8; d <= 64; d += 8) st::stitch_frame(off, p.frame(d).data());
  const uint32_t* otop = off.canvas.row_data(0);
  bool differs = false;
  for (int y = H; y < off.rows && !differs; ++y) {
    const uint32_t* row = off.canvas.row_data(y);
    for (int x = 0; x < off.x0; ++x) differs = differs || row[x] != otop[x];
  }
  CHECK(differs, "关闭侧栏继承：追加行保留这一帧自己的边距像素（对照）");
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
  CHECK(s.canvas.size() == static_cast<std::size_t>(s.max_rows) * W,
        "到顶时按需扩容到 max_rows 封顶");
  CHECK(st::output_rows(s) <= s.max_rows, "满行时只读输出高度不超过 max_rows");

  st::State edge;
  st::start(edge, 64, 32);
  edge.rows = edge.max_rows;
  edge.pos = edge.max_rows - 10;  // rest=10 < h：旧公式会把尾部补出 max_rows
  CHECK(st::output_rows(edge) == edge.max_rows,
        "满行边界：被扣住的页脚按 max_rows 封顶，不把输出顶出上限");
  st::free_all(edge);
}

// 持续抓帧时调用方用同一个 vector 反复抓帧；owned 版本必须与普通指针版本输出完全一致，
// 且每次交换后 last_frame 都要是最新帧（页脚补全 / 标注取样都靠它），调用方拿回的
// 缓冲区保持 w*h 大小、与 last_frame 不共用内存，下一拍才能安全覆盖。
void test_owned_frame_swap() {
  const int W = 64, H = 48, foot = 8;
  FooterPage p(W, 400, H, foot);
  st::State fast, ref;
  st::start(fast, W, H);
  st::start(ref, W, H);
  std::vector<uint32_t> buf = p.frame(0);
  CHECK(st::stitch_frame_owned(fast, buf), "owned 首帧入画布");
  CHECK(fast.last_frame == p.frame(0), "交换后 last_frame 保存首帧");
  CHECK(buf.size() == static_cast<std::size_t>(W) * H,
        "调用方拿回的缓冲区仍为 w*h（下一拍可直接抓帧）");
  CHECK(buf.data() != fast.last_frame.data(), "调用方缓冲与 last_frame 不共用同一块内存");
  st::stitch_frame(ref, p.frame(0).data());
  for (int d = 8; d <= 64; d += 8) {
    const std::vector<uint32_t> next = p.frame(d);
    std::copy(next.begin(), next.end(), buf.begin());
    CHECK(st::stitch_frame_owned(fast, buf), "owned 滚动帧返回有变化");
    st::stitch_frame(ref, next.data());
    CHECK(fast.last_frame == next, "每拍交换后 last_frame 是最新帧（供页脚与标注取样）");
    CHECK(buf.size() == static_cast<std::size_t>(W) * H &&
              buf.data() != fast.last_frame.data(),
          "每拍交换后缓冲区尺寸不变且不别名");
  }
  const std::vector<uint32_t> still = p.frame(64);
  std::copy(still.begin(), still.end(), buf.begin());
  CHECK(!st::stitch_frame_owned(fast, buf), "owned 静止帧返回 false（与普通路径去重一致）");
  st::stitch_frame(ref, still.data());
  CHECK(fast.last_frame == still && ref.last_frame == still,
        "owned 静止帧后 last_frame 仍为当前帧");
  CHECK(fast.rows == ref.rows && fast.pos == ref.pos, "owned 路径的定位与行数与普通路径一致");
  st::stitch_finish(fast);
  st::stitch_finish(ref);
  CHECK(fast.rows == ref.rows, "owned 路径的页脚补全行数一致");
  std::vector<uint32_t> a(static_cast<std::size_t>(fast.rows) * W);
  std::vector<uint32_t> b(static_cast<std::size_t>(ref.rows) * W);
  fast.canvas.copy_rows_to(a.data(), fast.rows);
  ref.canvas.copy_rows_to(b.data(), ref.rows);
  CHECK(a == b, "owned 路径最终画布逐像素一致");

  std::vector<uint32_t> wrong(1, 0);
  CHECK(!st::stitch_frame_owned(fast, wrong), "尺寸不匹配的 owned 缓冲被拒绝");
  st::free_all(fast);
  st::free_all(ref);
  CHECK(fast.last_frame.capacity() == 0 && fast.chash.capacity() == 0 &&
            fast.fhash.capacity() == 0 && fast.phash.capacity() == 0 &&
            fast.table.capacity() == 0 && fast.vote.capacity() == 0,
        "free_all 用 swap 归还全部拼接辅助缓冲容量");
}

// 借用型帧只保留调用方稳定像素区的视图，不在 State 里再复制一份 w*h。
// 防的是长截图启动 / 每拍抓帧各保留一份整屏缓冲，4K 选区会把峰值推高几十 MiB。
void test_borrowed_frame_view() {
  const int W = 64, H = 48;
  st::State s;
  st::start(s, W, H);
  Page p(W, 400, H);
  std::vector<uint32_t> first = p.frame(0);
  std::vector<uint32_t> second = p.frame(8);

  CHECK(st::stitch_frame_borrowed(s, first.data()), "借用型首帧入画布");
  CHECK(st::last_frame_data(s) == first.data(), "首帧只保存借用视图");
  CHECK(s.last_frame.capacity() == 0, "借用首帧不分配拥有型最近帧");
  CHECK(st::stitch_frame_borrowed(s, second.data()), "借用型滚动帧入画布");
  CHECK(st::last_frame_data(s) == second.data(), "借用视图切换到最新帧");
  CHECK(s.last_frame.capacity() == 0, "借用滚动帧不产生整帧副本");
  st::stitch_finish(s);
  CHECK(s.rows == H + 8, "借用型收尾仍能补齐页脚");
  st::free_all(s);
  CHECK(st::last_frame_data(s) == nullptr, "释放会话后清除借用视图");
}

}  // namespace

int main() {
  auto run = [](const char* name, void (*fn)()) {
    std::fprintf(stderr, "--> %s\n", name);
    fn();
    std::fprintf(stderr, "<-- %s done\n", name);
  };
  run("test_start", test_start);
  run("test_canvas_grows_on_demand", test_canvas_grows_on_demand);
  run("test_canvas_blocks_keep_addresses_and_limit", test_canvas_blocks_keep_addresses_and_limit);
  run("test_strip_hash", test_strip_hash);
  run("test_first_frame_and_dedup", test_first_frame_and_dedup);
  run("test_scroll_stitch", test_scroll_stitch);
  run("test_footer_hold", test_footer_hold);
  run("test_lost", test_lost);
  run("test_relocate_after_lost", test_relocate_after_lost);
  run("test_sticky_header", test_sticky_header);
  run("test_sticky_off_keeps_plain_scroll", test_sticky_off_keeps_plain_scroll);
  run("test_top_fixed_detect", test_top_fixed_detect);
  run("test_side_fixed", test_side_fixed);
  run("test_max_rows", test_max_rows);
  run("test_owned_frame_swap", test_owned_frame_swap);
  run("test_borrowed_frame_view", test_borrowed_frame_view);

  if (g_fail != 0) {
    std::fprintf(stderr, "\n%d check(s) FAILED\n", g_fail);
    return 1;
  }
  std::fprintf(stderr, "\nall checks passed\n");
  return 0;
}
