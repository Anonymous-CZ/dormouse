// 鼠标统计（3.43.0）：低级鼠标钩子（WH_MOUSE_LL）统计当日各按键点击次数与移动轨迹像素。
//
// 与 keyboard_count 同一套「钩子线程 + 进程级原子量」结构，也共用同一个开关（设置页的
// 「数据页」开关）：关着时两个钩子都不挂，开销为 0。契约与踩坑逐条对齐 keyboard_count.h：
//   1) 回调必须在毫秒级返回（超时会被系统静默摘钩，表现是「数着数着就不涨了」）。
//      回调里只做：判断消息类型、一次原子自增 / 一次浮点累加。**不做任何分配、不做文件 IO、
//      不调 GetLocalTime**（日期判定用 1 秒节流的缓存，见 mouse_count.cpp 的 cached_local_day）。
//   2) 轨迹口径照搬 Tools3000 的 MouseHook::recordHookMessageStats：相邻两个 WM_MOUSEMOVE
//      之间的欧氏距离累加，**单步位移超过 2000 像素就丢弃**（FPS 游戏的 SetCursorPos 回中、
//      RDP 切屏与锁屏唤醒会造出跨屏瞬移，不去掉的话一天能多出几十万像素的假轨迹）。
//      累计**就在这一个钩子回调里顺带完成**：不再装第二个钩子、也不起高频轮询线程 ——
//      这是「轨迹统计」能被接受的前提（多一个 1000Hz 回调源就是多一份系统开销）。
//   3) 点击只数**按下**（WM_*BUTTONDOWN），逐键分开计：左键 / 右键 / 中键 / 侧键1（XBUTTON1）/
//      侧键2（XBUTTON2）。滚轮按 Tools3000 StatsManager 的口径记为 scrolls（WM_MOUSEWHEEL
//      事件数，不区分上 / 下滚，也不进「点击」总数 —— 滚轮不是点击）。左键双击会产生两条
//      DOWN，两个都算（就是两次点击）。
//   4) 计数仅当日有效（带所属本地日期 YYYYMMDD，跨天清零；首次只初始化）。
//   5) 主窗口销毁前必须 stop()：钩子线程若活过窗口销毁，钩子会一直白挂在系统链上到进程退出。
//
// 数据由 gui/stats_host 按日并入 stats_daily.json 持久化（本模块自己只记「今天」）。
#pragma once

#include <cstdint>

namespace mouse_count {

// 当日统计快照（值语义，调用方拷贝走）。
struct Snapshot {
  std::uint64_t left_clicks = 0;    // 左键
  std::uint64_t right_clicks = 0;   // 右键
  std::uint64_t middle_clicks = 0;  // 中键
  std::uint64_t x1_clicks = 0;      // 侧键1（XBUTTON1）
  std::uint64_t x2_clicks = 0;      // 侧键2（XBUTTON2）
  std::uint64_t scrolls = 0;        // 滚轮事件数（不区分上 / 下，不进 clicks()）
  double distance_px = 0.0;         // 当日鼠标轨迹累计像素
  int day = 0;                      // 这份数据所属的本地日期（YYYYMMDD，0 = 尚未初始化）

  // 「今日鼠标点击」= 五个按键之和。滚轮不计（它不是点击）。
  std::uint64_t clicks() const {
    return left_clicks + right_clicks + middle_clicks + x1_clicks + x2_clicks;
  }
};

// 起后台钩子线程（本身不装钩，装不装由 set_enabled 决定）。幂等。
void start();

// 停钩子线程并卸钩。幂等。**必须在主窗口销毁前调用。**
void stop();

// 钩子线程是否已启动。
bool running();

// 开关：true = 确保钩子已装并开始统计，false = 卸钩、不再统计。幂等。
void set_enabled(bool on);
bool enabled();

// 取当日快照。线程安全。内部会先做一次跨天判定：若已跨天则清零后再返回。
Snapshot snapshot();

// 立即清零并记录为「今天」。不改变开关（「重置今日」与调试用）。
void reset_day();

// 启动恢复：把持久化里的「今天」写回计数基数（重启后今日数据继续累加）。
// day 必须是今天；不属于今天的记录一律忽略（避免把昨天的基数算进今天）。
void restore_day(int day, const Snapshot& saved);

}  // namespace mouse_count
