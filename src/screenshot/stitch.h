// 长截图拼接算法（3.31.0）。
//
// 与 screenshot_naming.h / screenshot_math.h 同一约定：**刻意不 include <windows.h>`**。
// 像素由调用方提供（BGRA，一行 w 个），可以是 vector，也可以是会话 DIB 的借用视图，
// 本头只做纯数据运算，因此 test/test_stitch.cpp 能在无显示器的机器上独立链接验证。
//
// 算法照搬 sniplite 的 scroll.c（手动滚动长截图）：
//   · 每行水平分 STRIPS 条（左右各留 w/16 边距——滚动条以自己的速度移动，
//     混进匹配会把整行哈希搅乱），每条一个 64 位哈希；
//   · 帧中与上一帧哈希相同的行**跳过**：静止内容（侧栏、页眉）不携带页面位移信息；
//   · 帧中「稀有」的行（哈希在画布上存在且不泛滥）为能匹配的每个画布行投票，
//     bin = canvas_row - y - base；获胜 bin 需 most >= max(16, h/8) 且 >= 2×runner-up
//     （清晰领先），否则检查帧与画布原地一致则不动，再否则 lost（该帧丢弃）；
//   · 画布只从末尾增长：页眉只出现一次；底部不随页面移动的行（页脚）先扣住，
//     误追加就回滚，最终 stitch_finish() 补上；
//   · 顶部固定区（sticky 表头 / 工具条，3.34.0）：帧顶与**画布顶**哈希一致的行不参与
//     投票、也不追加。页脚的镜像，但判据必须用画布顶而不是上一帧 —— lost 之后
//     phash 是一帧被丢弃的画面，与表头对不上；而画布顶就是首帧顶部，表头只可能在那里。
//     不排除的后果：表头行在 lost 之后照样能匹配到画布顶部，把视口拉回去，
//     长图中间就多出一截表头副本（用户报的「拼出重复块」）；
//   · 左右侧栏（side_fixed，默认关）：边距列不在哈希采样范围内（x0 已排除滚动条），
//     所以可以安全地把追加行的边距列统一成画布首行，避免侧栏高亮变化污染长图；
//   · 定位窗口（pos±h）找不到时，再在**整个画布**上找一次（3.33.6）：过冲之后用户往往
//     只往回滚一点点，那已经落在窗口外了，全画布重定位能直接接上而不必滚回原位。
//
// 为什么这些判断必须可单测：错位、重复、丢行在离屏截图里看不出来——用户在
// 真实页面上滚一次才知道「长图中间多了一段 / 少了一段」，而那已经到用户手里了。
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

namespace screenshot::stitch {

inline constexpr int kStrips = 8;          // 每行水平分块数
inline constexpr int kMaxRows = 32000;    // 长图最大行数
inline constexpr int kMaxPixels = 40000000; // 长图最大像素（160MB @32bpp）

// 画布按行分块：每块至多 64 行 / 1MiB，最后一块精确截到 max_rows。
// 不能用 vector::resize 模拟容量封顶：MSVC 仍会按 1.5 倍分配 capacity，且迁移时
// 旧、新整张画布同时存活。分块只申请新增行，旧像素地址不变，也不需要复制历史画布。
// 对外只提供行地址与批量拷贝，禁止把分块画布误当成连续内存。
class RowCanvas {
 public:
  void reset(int width, int max_rows) {
    clear();
    width_ = width;
    max_rows_ = max_rows;
    block_rows_ = std::max(1, std::min(64, (256 * 1024) / width));
    blocks_.reserve(static_cast<std::size_t>((max_rows + block_rows_ - 1) / block_rows_));
  }

  bool ensure_rows(int rows) {
    if (rows < 0 || rows > max_rows_ || width_ <= 0) return false;
    while (allocated_rows_ < rows) {
      const int count = std::min(block_rows_, max_rows_ - allocated_rows_);
      // 只扩容、不初始化：新块的全部已提交行都会由 write_rows 覆盖，调用方也只读
      // [0, rows) 的已提交行。make_unique<T[]> 会先把最多 1MiB 清零再立刻覆写，纯浪费。
      std::unique_ptr<uint32_t[]> block(new uint32_t[static_cast<std::size_t>(count) * width_]);
      blocks_.push_back(std::move(block));
      allocated_rows_ += count;
    }
    return true;
  }

  uint32_t* row_data(int row) {
    return blocks_[static_cast<std::size_t>(row / block_rows_)].get() +
           static_cast<std::size_t>(row % block_rows_) * width_;
  }
  const uint32_t* row_data(int row) const {
    return blocks_[static_cast<std::size_t>(row / block_rows_)].get() +
           static_cast<std::size_t>(row % block_rows_) * width_;
  }

  void write_rows(int row, const uint32_t* source, int count) {
    while (count > 0) {
      const int n = std::min(count, block_rows_ - row % block_rows_);
      const std::size_t pixels = static_cast<std::size_t>(n) * width_;
      std::memcpy(row_data(row), source, pixels * sizeof(uint32_t));
      source += pixels;
      row += n;
      count -= n;
    }
  }

  void copy_rows_to(uint32_t* target, int count) const {
    for (int row = 0; row < count;) {
      const int n = std::min(count - row, block_rows_);
      const std::size_t pixels = static_cast<std::size_t>(n) * width_;
      std::memcpy(target, row_data(row), pixels * sizeof(uint32_t));
      target += pixels;
      row += n;
    }
  }

  // 追加到 vector 尾部。调用方先 reserve 后，这里不会 reallocate，也不会像 resize
  // 那样先把整张长图清零再覆写；build_final_image 用它把分块画布直接拼进输出。
  void append_rows_to(std::vector<uint32_t>& out, int count) const {
    for (int row = 0; row < count;) {
      const int n = std::min(count - row, block_rows_);
      const std::size_t pixels = static_cast<std::size_t>(n) * width_;
      const uint32_t* src = row_data(row);
      out.insert(out.end(), src, src + pixels);
      row += n;
    }
  }

  std::size_t size() const { return static_cast<std::size_t>(allocated_rows_) * width_; }
  std::size_t capacity() const { return size(); }
  bool empty() const { return allocated_rows_ == 0; }
  void clear() {
    std::vector<std::unique_ptr<uint32_t[]>>().swap(blocks_);
    width_ = max_rows_ = allocated_rows_ = 0;
  }

 private:
  int width_ = 0;
  int max_rows_ = 0;
  int block_rows_ = 1;
  int allocated_rows_ = 0;
  std::vector<std::unique_ptr<uint32_t[]>> blocks_;
};

// 一行的哈希槽：key=0 表示空闲（真实哈希经 +1 偏移后永不为 0）。
struct Slot {
  uint32_t key = 0;
  int n = 0;               // 画布上拥有该哈希的行数
  int row[3] = {0, 0, 0};  // 其中至多 3 行（泛滥哈希不携带定位信息）
};

struct State {
  int w = 0;
  int h = 0;
  int x0 = 0;   // 左边距（= w/16，滚动条被排除在匹配之外）
  int sw = 0;   // 每条宽度
  int rows = 0; // 画布已提交行数
  int pos = 0;  // 上一帧定位到的画布行（帧顶行）
  int max_rows = 0;
  int head = 0; // 本帧检测到的顶部固定区行数（0 = 没有）
  bool first = true; // 还没放过第一帧
  bool lost = false; // 当前帧没定位上（滚太快）
  bool full = false; // 画布到顶
  // 顶部固定区检测（3.34.0，设置页开关，默认开）：帧顶与画布顶一致的行不投票、不追加。
  bool sticky_top = true;
  // 左右侧栏继承（3.34.0，设置页开关，默认关）：追加行的边距列统一成画布首行。
  bool side_fixed = false;

  RowCanvas canvas;             // 分块 BGRA，读取用 row_data，输出用 copy_rows_to
  std::vector<uint32_t> chash;   // rows * kStrips，画布行哈希
  std::vector<uint32_t> fhash;   // h * kStrips，当前帧哈希
  std::vector<uint32_t> phash;   // h * kStrips，上一帧哈希
  std::vector<uint32_t> last_frame; // 拥有型路径的最近一帧（w*h，借用型路径为空）
  const uint32_t* last_frame_view = nullptr; // 借用型路径的最近一帧，不拥有其内存
  std::vector<Slot> table;       // 哈希槽表（place 期间复用）
  std::vector<int> vote;         // 2h+1 个投票桶
  int tsize = 0;                // 槽表大小（2 的幂）
};

// 初始化（w×h 选区）。失败返回 false（尺寸不合法）。
inline bool start(State& st, int w, int h) {
  if (w < 32 || h < 32) return false; // 太小的选区不值得长截图（sniplite 同款下限）
  st.w = w;
  st.h = h;
  st.first = true;
  st.lost = false;
  st.full = false;
  st.rows = 0;
  st.pos = 0;
  st.head = 0;
  std::vector<uint32_t>().swap(st.last_frame);
  st.last_frame_view = nullptr;
  st.max_rows = std::max(std::min(kMaxRows, kMaxPixels / w), 2 * h);
  st.x0 = w / 16;
  st.sw = std::max((w - 2 * st.x0) / kStrips, 1);
  st.tsize = 1024;
  while (st.tsize < 6 * h) st.tsize *= 2;
  // 画布按需增长（3.40.10）：原来 start() 就 assign(max_rows * w) 一次性提交最多
  // kMaxPixels(4000 万像素)=160MB 私有内存 —— 绝大多数会话只拼出几屏，却在开始时
  // 就吃满峰值（Argus 实测 126.8 MiB）。这里只清空旧会话，真正的扩容在 append()。
  st.canvas.reset(w, st.max_rows);
  st.chash.assign(static_cast<std::size_t>(st.max_rows) * kStrips, 0);
  st.fhash.assign(static_cast<std::size_t>(h) * kStrips, 0);
  st.phash.assign(static_cast<std::size_t>(h) * kStrips, 0);
  // 最近帧只在普通 / owned 路径首次入帧时获得所有权。持续抓屏路径可以直接借用
  // 会话 DIB 的像素，避免在启动时先清零一份 w*h 缓冲（4K 选区约 32MiB）。
  st.table.assign(static_cast<std::size_t>(st.tsize), Slot{});
  st.vote.assign(static_cast<std::size_t>(2 * h + 1), 0);
  return true;
}

// 保证画布至少容纳 need_rows 行；分块增长不搬移旧像素，实际分配不超过 max_rows。
inline bool ensure_canvas_rows(State& st, int need_rows) {
  return st.canvas.ensure_rows(need_rows);
}

inline void free_all(State& st) {
  st.canvas.clear();
  std::vector<uint32_t>().swap(st.chash);
  std::vector<uint32_t>().swap(st.fhash);
  std::vector<uint32_t>().swap(st.phash);
  std::vector<uint32_t>().swap(st.last_frame);
  st.last_frame_view = nullptr;
  std::vector<Slot>().swap(st.table);
  std::vector<int>().swap(st.vote);
}

// 一行的一块的哈希：两个乘法链交错（乘法重叠，流水线友好），取高 32 位。
// 0 视为空闲，故 +1 偏移——槽表用 key==0 判空闲，0 会被当成空槽反复撞。
inline uint32_t strip_hash(const uint32_t* p, int n) {
  uint64_t a = 0x9E3779B97F4A7C15ull, b = 0xC2B2AE3D27D4EB4Full, v;
  int i = 0;
  for (; i + 4 <= n; i += 4) {
    std::memcpy(&v, p + i, 8);
    a = (a ^ v) * 0xFF51AFD7ED558CCDull;
    std::memcpy(&v, p + i + 2, 8);
    b = (b ^ v) * 0xC4CEB9FE1A85EC53ull;
  }
  for (; i < n; ++i) a = (a ^ p[i]) * 0xFF51AFD7ED558CCDull;
  a = (a ^ (b >> 32 | b << 32)) * 0x9E3779B97F4A7C15ull;
  const uint32_t h = static_cast<uint32_t>(a >> 32);
  return h + (h == 0 ? 1u : 0u); // 0 表示空闲，+1 偏移
}

// 帧哈希：fhash[y*kStrips+s] = 第 y 行第 s 块的哈希。
inline void hash_frame(State& st, const uint32_t* frame) {
  for (int y = 0; y < st.h; ++y) {
    const uint32_t* row = frame + static_cast<std::size_t>(y) * st.w + st.x0;
    uint32_t* out = st.fhash.data() + static_cast<std::size_t>(y) * kStrips;
    for (int s = 0; s < kStrips; ++s) {
      out[s] = strip_hash(row + static_cast<std::size_t>(s) * st.sw, st.sw);
    }
  }
}

inline Slot* slot_of(State& st, uint32_t key) {
  const unsigned mask = static_cast<unsigned>(st.tsize) - 1;
  unsigned i = key & mask;
  while (st.table[i].key != 0 && st.table[i].key != key) i = (i + 1) & mask;
  return &st.table[i];
}

// 顶部固定区行数：帧顶与画布顶哈希一致、且连续的行（上限 h/3，至少 4 行才算）。
// 判据用 chash 而不是 phash：lost 之后 phash 是被丢弃的那一帧，与表头对不上，
// 于是表头行会以为「自己动了」而参与投票，把 at 拉到画布顶 —— 长图中间就多出表头副本。
inline int detect_top_fixed(const State& st) {
  if (!st.sticky_top || st.rows < 8) return 0;
  const int cap = std::min(st.h / 3, st.rows);
  int top = 0;
  while (top < cap &&
         std::memcmp(st.fhash.data() + static_cast<std::size_t>(top) * kStrips,
                     st.chash.data() + static_cast<std::size_t>(top) * kStrips,
                     kStrips * sizeof(uint32_t)) == 0) {
    ++top;
  }
  // 太短的一串相同行更可能是页面顶部的静态内容（文档标题、首屏 banner）而不是固定区；
  // 误判的代价是这几行不参与定位，容易变成 lost。
  return top >= 4 ? top : 0;
}

// 在画布行范围 [lo, hi) 内投票定位（3.33.6 从 place() 抽出来：全画布重定位要复用）。
// 帧顶行 at 的候选区间是 [lo-h, hi+h)，因此 bin 数 = (hi-lo) + 2h + 1。
inline bool place_window(State& st, int lo, int hi, int* at) {
  const int h = st.h;
  if (hi <= lo) return false;
  const int base = lo - h;
  const int nbin = (hi - lo) + 2 * h + 1;
  std::vector<int>& vote = st.vote;
  // 全画布重定位要的 bin 数比窗口大得多：只在需要时扩容，正常每拍只做清零（不重新分配）。
  if (static_cast<int>(vote.size()) < nbin) {
    vote.assign(static_cast<std::size_t>(nbin), 0);
  } else {
    std::fill(vote.begin(), vote.begin() + nbin, 0);
  }

  for (int s = 0; s < kStrips; ++s) {
    std::fill(st.table.begin(), st.table.end(), Slot{});
    for (int r = lo; r < hi; ++r) {
      const uint32_t key = st.chash[static_cast<std::size_t>(r) * kStrips + s];
      Slot* e = slot_of(st, key);
      e->key = key;
      if (e->n < 3) e->row[e->n] = r;
      ++e->n;
    }
    // 帧顶固定区（st.head）不投票：它在画布上已经有一份（首帧顶部），
    // 让它参与只会把 at 拉到画布顶部，正文反而被当成「没动」。
    for (int y = st.head; y < h; ++y) {
      const uint32_t key = st.fhash[static_cast<std::size_t>(y) * kStrips + s];
      if (key == st.phash[static_cast<std::size_t>(y) * kStrips + s]) {
        continue; // 与上一帧相同：没动，说不出页面去哪了
      }
      const Slot* e = slot_of(st, key);
      if (e->key == 0 || e->n > 3) {
        continue; // 画布上没有，或到处都是（纯背景）
      }
      for (int j = 0; j < e->n; ++j) {
        const int bin = e->row[j] - y - base;
        if (bin >= 0 && bin < nbin) ++vote[bin];
      }
    }
  }

  int best = -1, most = 0, next = 0;
  const int need = std::max(16, h / 8);
  for (int i = 0; i < nbin; ++i) {
    if (vote[i] > most) {
      most = vote[i];
      best = i;
    }
  }
  for (int i = 0; i < nbin; ++i) {
    if (i != best && vote[i] > next) next = vote[i];
  }
  if (most >= need && most >= 2 * next) {
    *at = base + best;
    return true;
  }
  return false;
}

// 帧在画布上的位置。返回 false 表示定位不上（lost）。
inline bool place(State& st, int* at) {
  const int lo = std::max(st.pos - st.h, 0);
  const int hi = std::min(st.pos + 2 * st.h, st.rows);
  if (place_window(st, lo, hi, at)) return true;

  // 投票不明确：帧与画布在当前位置是否一致（页面没动，只是原地变了点东西）。
  // 顶部固定区不算：它每一帧都一样，会把「页面其实滚了」误判成原地不动。
  int same = 0, all = 0;
  for (int y = std::max(st.head, std::max(0, -st.pos)); y < st.h && st.pos + y < st.rows; ++y) {
    const uint32_t* f = st.fhash.data() + static_cast<std::size_t>(y) * kStrips;
    const uint32_t* c = st.chash.data() + static_cast<std::size_t>(st.pos + y) * kStrips;
    for (int s = 0; s < kStrips; ++s) same += (f[s] == c[s] ? 1 : 0);
    all += kStrips;
  }
  *at = st.pos;
  return all > 0 && same * 4 >= all;
}

// 侧栏继承：把 [from_row, rows) 的左右边距列换成画布首行的同列像素。
// 安全性来自采样范围：strip_hash 只覆盖 [x0, x0 + kStrips*sw)，而 x0 = w/16 的边距列
// （滚动条 / 固定侧栏所在位置）本来就不参与匹配，覆盖它们不会让 chash 与像素失配。
inline void inherit_sides(State& st, int from_row) {
  if (!st.side_fixed || st.x0 <= 0 || st.rows <= 1) return;
  const std::size_t w = static_cast<std::size_t>(st.w);
  const std::size_t nx = static_cast<std::size_t>(st.x0);
  const uint32_t* top = st.canvas.row_data(0);
  for (int r = std::max(from_row, 1); r < st.rows; ++r) {
    uint32_t* row = st.canvas.row_data(r);
    std::memcpy(row, top, nx * sizeof(uint32_t));
    std::memcpy(row + w - nx, top + w - nx, nx * sizeof(uint32_t));
  }
}

// 画布从末尾追加 n 行（帧的第 y 行起）。到顶即停。
inline void append(State& st, const uint32_t* frame, int y, int n) {
  n = std::min(n, st.max_rows - st.rows);
  if (n <= 0) return;
  if (!ensure_canvas_rows(st, st.rows + n)) return;
  const int from_row = st.rows;
  const std::size_t row = static_cast<std::size_t>(st.w);
  st.canvas.write_rows(st.rows, frame + static_cast<std::size_t>(y) * row, n);
  std::memcpy(st.chash.data() + static_cast<std::size_t>(st.rows) * kStrips,
              st.fhash.data() + static_cast<std::size_t>(y) * kStrips,
              static_cast<std::size_t>(n) * kStrips * sizeof(uint32_t));
  st.rows += n;
  st.full = st.rows >= st.max_rows;
  inherit_sides(st, from_row);
}

// stitch_frame 的实现。owned_frame 非空时，函数末尾把调用方缓冲区与 last_frame 交换，
// 省掉每拍一次整帧 memcpy；交换后 frame 指针指向旧 last_frame，不能再读。
inline bool stitch_frame_impl(State& st, const uint32_t* frame,
                              std::vector<uint32_t>* owned_frame,
                              bool borrowed_frame) {
  hash_frame(st, frame);
  // 先定顶部固定区再定位：本帧的投票要跳过它（见 detect_top_fixed 的注释）。
  st.head = detect_top_fixed(st);
  bool changed = true;
  if (st.first) {
    st.first = false;
    append(st, frame, 0, st.h);
    // 与后续分支一致：首帧也要交换，否则第二帧拿去重时比的是全 0 的 phash
    std::swap(st.fhash, st.phash);
  } else {
    const bool same = std::equal(st.fhash.begin(), st.fhash.end(), st.phash.begin());
    if (same) {
      changed = false;
    } else {
      int at = 0;
      st.lost = !place(st, &at);
      if (st.lost) {
        // 全画布重定位（3.33.6）：lost 的典型场景是「一拍内页面走过一屏」，此后 place() 只在
        // pos±h 的窗口里找，用户往回滚一点点就落在窗口外，于是永远接不上、只能一路滚回去找。
        // 这里在整个画布上再找一次：找到就把视口挪过去（画布不动），继续正常拼接。
        int wide = 0;
        if (place_window(st, 0, st.rows, &wide)) {
          st.lost = false;
          at = wide;
        }
      }
      if (!st.lost && at != st.pos) {
        // 页脚扣留：底部与上一帧相同的行（页脚不随页面移动），先扣住不追加。
        int foot = 0;
        while (foot < st.h / 2 &&
               std::memcmp(st.fhash.data() + static_cast<std::size_t>(st.h - 1 - foot) * kStrips,
                           st.phash.data() + static_cast<std::size_t>(st.h - 1 - foot) * kStrips,
                           kStrips * sizeof(uint32_t)) == 0) {
          ++foot;
        }
        const int keep = st.pos + st.h - foot;
        if (foot > 0 && st.rows > keep && st.rows <= st.pos + st.h && keep > 0) {
          // 上一轮把页脚当正文追加了：回滚。
          st.rows = keep;
        }
        st.pos = at;
        // 追加起点两个钳制：
        //   · rows - at：帧顶之前的行画布已有（往回滚时是负数 = 帧顶还在画布下方，不追加）；
        //   · st.head：帧顶固定区（表头）在画布顶部已经有一份，再追加就是长图中间的重复块。
        const int to = st.h - foot;
        int from = st.rows - at;
        if (from >= 0 && from < st.head) from = st.head;
        if (from >= 0 && to > from) append(st, frame, from, to - from);
      }
      std::swap(st.fhash, st.phash);
    }
  }
  if (owned_frame != nullptr) {
    st.last_frame_view = nullptr;
    st.last_frame.swap(*owned_frame);
  } else if (borrowed_frame) {
    st.last_frame_view = frame;
    std::vector<uint32_t>().swap(st.last_frame);
  } else {
    st.last_frame_view = nullptr;
    st.last_frame.assign(frame, frame + static_cast<std::size_t>(st.w) * st.h);
  }
  return changed;
}

// 放一帧。返回 true 表示画布有变化（第一帧 / 定位成功并追加）。
// 与上一帧哈希完全相同则返回 false（页面没动，整帧跳过）。
inline bool stitch_frame(State& st, const uint32_t* frame) {
  return stitch_frame_impl(st, frame, nullptr, false);
}

// 零拷贝版本：frame 必须恰好是 w*h 个 BGRA 像素。函数返回后它与 st.last_frame
// 交换了底层存储，调用方拿回的旧缓冲可直接作为下一拍的抓帧目标（尺寸不变）。
// 适合持续抓帧会话；不会减少峰值（本来就需要最近一帧），但省掉每拍整帧 memcpy。
inline bool stitch_frame_owned(State& st, std::vector<uint32_t>& frame) {
  if (st.w <= 0 || st.h <= 0 ||
      frame.size() != static_cast<std::size_t>(st.w) * static_cast<std::size_t>(st.h)) {
    return false;
  }
  // owned API 保证调用方在交换后仍拿回一块同尺寸缓冲。延迟分配只针对借用型
  // 持续抓帧路径，因此把这块备用缓冲放到首次真正使用 owned API 时才创建。
  if (st.last_frame.size() != frame.size()) {
    st.last_frame.assign(frame.size(), 0);
  }
  return stitch_frame_impl(st, frame.data(), &frame, false);
}

// 借用型版本：frame 必须在下一次调用前保持有效。适合会话内复用的 DIB section，
// 拼接只在当前调用中读取它，结束后由 State 保存指针供绘制与收尾取样，不复制整帧。
inline bool stitch_frame_borrowed(State& st, const uint32_t* frame) {
  if (st.w <= 0 || st.h <= 0 || frame == nullptr) return false;
  return stitch_frame_impl(st, frame, nullptr, true);
}

inline const uint32_t* last_frame_data(const State& st) {
  if (st.last_frame_view != nullptr) return st.last_frame_view;
  return st.last_frame.empty() ? nullptr : st.last_frame.data();
}

// 结束：把扣住的页脚补上（最后一帧在画布下方还有 h-rest 行）。
inline void stitch_finish(State& st) {
  if (st.rows <= 0) return;
  const int rest = st.rows - st.pos;
  if (!st.lost && rest >= 0 && rest < st.h) {
    append(st, last_frame_data(st), rest, st.h - rest);
  }
}

// 只读输出高度：画布已提交行 + 仍被扣住的页脚（stitch_finish 的只读等价）。
// 另存为前用它预检行数，避免先分配整图再弹模态对话框。lost / 空画布不补尾；
// 满行时尾部同样按 max_rows 封顶，不能比画布上限多出半屏。
inline int output_rows(const State& st) {
  if (st.rows <= 0) return 0;
  const int rest = st.rows - st.pos;
  if (!st.lost && rest >= 0 && rest < st.h) {
    const int room = std::max(0, st.max_rows - st.rows);
    return st.rows + std::min(st.h - rest, room);
  }
  return st.rows;
}

// 注意：不提供「把页脚并入画布」的接口。页脚不属于画布的增长序列 —— 一旦并入，
// 继续滚动时正文会从页脚之后开始追加，页脚就卡在长图中间了。所以页脚只由
// stitch_finish / 会话里的只读 build_final_image 在**输出**时补一次，
// 画布本身（标注用的坐标系）永远只有正文。

}  // namespace screenshot::stitch
