// 键盘按键计数（3.43.0）：低级键盘钩子（WH_KEYBOARD_LL）统计当日各 VK 的按下次数。
//
// 与 gui/hotkey_host、gui/input_lock 同一套「钩子线程 + 进程级原子量」结构，但目标最简单：
// **只数、不拦**。回调永远 CallNextHookEx 放行，绝不吞键。
//
// 几条必须守住的约束（每条都对应一次真实的坑）：
//   1) 回调必须在毫秒级返回。低级钩子超时（LowLevelHooksTimeout，默认 3s）会被系统**静默摘钩**，
//      表现是「数着数着就不涨了」，事后无从查证。因此回调里只做：判断按下/松开、读一次
//      1 秒节流的本地时间缓存（日期 + 小时，1 秒内不重复调 GetLocalTime）、两次原子自增
//      （VK 桶与小时桶）。绝不读 UiState、绝不碰 GDI+、绝不做 I/O。
//   2) 自动重复（按住不放）不能重复计数。LL 钩子对自动重复会连发多个 WM_KEYDOWN，没有专门的
//      「这是重复」标志位，因此本模块自行记账「哪些 VK 当前处于按下态」（down[] 只有钩子线程
//      读写）：已在按下态时收到的 keydown 视为自动重复，跳过；收到 keyup 才清位。
//   3) 计数仅当日有效。数据带一个所属本地日期（YYYYMMDD），事件到来与快照读取时都比对当前日期，
//      不同则清零（跨天自动重置）。首次（日期为 0）只初始化不清零。
//   4) 计数用原子量（每 VK 一个 std::atomic<uint32_t>），热路径无锁；只有「跨天清零」这种
//      一天一次的动作才取一次互斥量 —— 避免在回调里做 O(256) 的清理。
//   5) 关闭开关 = 卸载钩子、不再计数（差量装卸，不是「装了但回调立刻 return」）。
//      关着时一个钩子都不挂，开销为 0；已计下的当日数据保留，重新打开后同日继续累加。
//   6) 主窗口销毁前必须 stop()：钩子线程若活过窗口销毁，钩子会一直白挂在系统链上到进程退出。
//
// 数据由 gui/stats_host 按日并入 %APPDATA%\dormouse\stats_daily.json 持久化（3.43.0）：
// 本模块自己只记「今天」，历史与落盘在宿主那一层，本模块不碰文件系统。
//
// 3.43.x 追加「当日分小时计数」（hourly[24]，下标 = 本地小时）：今日档折线要按小时画 24 个点，
// 而热路径（钩子回调）不能每次按键都调 GetLocalTime —— 因此日期与小时共用一份 **1 秒节流**的
// 本地时间缓存，跨小时 / 跨天都由缓存刷新自然覆盖（日期与小时一起更新，不会出现撕裂值）。
// 任何改写「当前日期」的路径（restore_day / reset_day / 跨天清零）都会作废这份缓存，
// 否则旧缓存会把刚恢复的今日数据当成「昨天的」再清一次。
#pragma once

#include <array>
#include <cstdint>

#include "keyboard_heat_math.h"  // kHourCount（小时槽数）

namespace keyboard_count {

// 当日计数快照（值语义，调用方拷贝走）。counts[vk] = 该 VK 当日按下次数。
struct Snapshot {
  std::array<std::uint32_t, 256> counts{};
  // 当日各小时按键数（3.43.x）：下标 = 本地小时 0..23，今日档折线直接用这一份。
  std::array<std::uint32_t, keyboard_heat::kHourCount> hourly{};
  std::int64_t day = 0;       // 这份数据所属的本地日期（YYYYMMDD，0 = 尚未初始化）
  std::uint64_t total = 0;    // counts 之和（方便页面直接用，避免每帧重算）
};

// 起后台钩子线程（本身不装钩，装不装由 set_enabled 决定）。幂等。
void start();

// 停钩子线程并卸钩。幂等。**必须在主窗口销毁前调用。**
void stop();

// 钩子线程是否已启动（离屏截图等不建窗口的路径不会启动它）。
bool running();

// 开关：true = 确保钩子已装并开始计数，false = 卸钩、不再计数。幂等。
// 与线程的启动顺序无关（先 set_enabled 后 start 也成立：线程起来会按当前开关同步一次）。
void set_enabled(bool on);
bool enabled();

// 取当日计数快照。线程安全。内部会先做一次跨天判定：若已跨天则清零后再返回。
Snapshot snapshot();

// 立即清零并记录为「今天」。不改变开关（给调试 / 手动重置用）。
void reset_day();

// 启动恢复（3.43.0 每日持久化）：把 stats_daily.json 里「今天」的按键数、VK 分布与分小时计数
// 写回计数基数，于是重启后今日数据继续累加、热力图接着上次亮、今日档折线不会从 0 重来。
//   · day 必须是今天（别的日期一律忽略，避免把昨天的数据算进今天）；
//   · keys_total 是持久化的当日总数。若它大于 counts 之和（历史文件里没有 keyMap），
//     差额记进「无分布基数」：总数按它算，逐键热力图只反映本次会话能归因的部分 ——
//     绝不能反过来把总数压成 0，那会让「历史总按键数」在重启后凭空掉一截；
//   · hourly 是持久化的当日各小时计数（旧文件没有这个字段时是全 0）。**按绝对值写回**，
//     因此不会「重启后重复累计」；旧文件缺这个字段时今日档折线就是一条平的 0 线，
//     但当日总数照旧，两者不同源是刻意的（宁可少画，不能凭总数编出小时分布）。
// 必须在钩子开始计数之前调用（gui/stats_host::init 在窗口创建早期调）。
void restore_day(int day, const std::array<std::uint32_t, 256>& counts,
                 std::uint64_t keys_total,
                 const std::array<std::uint32_t, keyboard_heat::kHourCount>& hourly);

}  // namespace keyboard_count
