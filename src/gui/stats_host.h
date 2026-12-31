// 每日统计宿主（3.43.0）：%APPDATA%\dormouse\stats_daily.json 的读入 / 合并 / 落盘。
//
// 为什么要有这一层（而不是让计数模块自己写文件）：
//   · keyboard_count / mouse_count 的钩子回调必须在毫秒级返回，磁盘 IO 绝不能进回调；
//     它们只记「今天」的原子量，历史与落盘归这里（UI 线程）；
//   · 页面要的是「历史总按键数 + 每日历史 + 今天实时值」的合并视图，合并口径只能有一份 ——
//     放页面里就会出现「KPI 的历史总数与图表各算一份，差一天就对不上」。
//
// 数据流：
//   启动  init()  ：读文件 → 把「今天」的按键 / 点击 / 轨迹 / VK 分布 / 分小时计数写回两个
//                   计数模块的基数（于是重启后今日数据继续累加、热力图接着上次亮、今日档
//                   折线接着上次画）；
//   每拍  tick()  ：把实时计数并进今天那条（内存），有变化则起 10 秒防抖落盘；
//   退出  flush() ：强制落盘（窗口销毁前调用）；
//   页面  snapshot()：同上合并后返回整份 Store（含今天实时值）；
//   重置  reset_today()：只清今天（按键 + 鼠标），历史每日数据保留。
//
// 全部函数**只在 UI 线程调用**（与 plan_host / settings_host 同一约定）：内部状态是模块级
// 静态变量，没有锁。唯一会跨线程的是它调用的 keyboard_count / mouse_count 快照（那些是原子的）。
#pragma once

#include <cstdint>

#include "stats_daily.h"

namespace gui::stats_host {

// 启动恢复：读 stats_daily.json（缺失 / 损坏按空处理）→ 恢复今天的计数基数。
// **只应在启动时调用一次**，且早于钩子开始计数（restore 是绝对值写入）。
void init();

// 每拍调用（主窗口 WM_TIMER 心跳）：合并实时计数，到期落盘。
void tick();

// 立即落盘（窗口销毁 / 退出前调用）。
void flush();

// 整份每日统计（今天那条已按实时计数合并）。页面每帧调用，拷贝走即可。
stats_daily::Store snapshot();

// 「重置今日」：清空今天的按键与鼠标统计（历史每日数据保留，今天的条目记 0）。
void reset_today();

// 当前本地日期（YYYYMMDD）。页面与宿主共用同一份编码。
int today_day();

}  // namespace gui::stats_host
