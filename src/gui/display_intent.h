// 在途下发意图（乐观值）：一次「已经下发给设备、正在等结果回来」的滑块数值。
//
// 解决的问题（快捷控制面板 / 显示与音量页的滑块「抽搐一下」）：松手后界面显示的是
// 设备真值，而设备真值往往比用户意图旧 —— 面板每次弹出都会先发一轮真值刷新，其中
// 逐屏亮度走 DDC/WMI 要数百毫秒，用户在这段时间里拖完松手，先回来的恰恰是「产生于
// 拖动之前」的刷新结果，滑块于是跳回旧值；紧接着本次下发的 apply 结果又把它跳到新值。
// 亮度行还有第二条路径：松手瞬间拖拽态被清掉，而那时逐屏真值仍是旧值（DDC 写入结果
// 要数百毫秒才回来），表现同样是「先跳回旧值再跳新值」。
//
// 规则：显示 = 在途意图优先，设备真值兜底；只有「产生于本次下发之后」的结果才解除
// 覆盖。新鲜度不靠时间戳、也不按 ReqKind 猜，而是靠 display_host 分配的请求序号：
// 序号按入队顺序分配，工作线程串行执行且 apply 优先于 refresh，因此序号更小的结果
// 一定产生于那次下发之前（见 gui/display_host.h 的请求序号契约）。
//
// 刻意不依赖 windows.h / GDI+ / 任何 GUI 状态：纯逻辑，配 test_display_intent 回归。
#pragma once

#include <cstdint>

namespace gui {
namespace display_intent {

// 一次在途下发。monitor_index 的语义与 display::set_brightness 对齐：
// < 0 = 全部屏；音量的影响范围本来就是全局的，恒填 -1。
struct Pending {
  bool active = false;
  uint64_t seq = 0;  // display_host 分配的请求序号
  int value = 0;     // 用户拖到的目标值
  int monitor_index = -1;
};

// 记录一次下发开始。seq == 0 表示请求未被接受（后台执行器没起来 / 离屏渲染路径），
// 此时刻意不建立覆盖：不会有结果回来解锁，覆盖只会把该滑块永久钉在本地值上。
inline void begin(Pending& p, uint64_t seq, int value, int monitor_index) {
  if (seq == 0) return;
  p.active = true;
  p.seq = seq;
  p.value = value;
  p.monitor_index = monitor_index;
}

inline void clear(Pending& p) { p = Pending{}; }

// 结果落地后调用：result_seq >= p.seq 说明这份数据产生于本次下发之后，可以解除覆盖、
// 回到设备真值；更早的结果（典型是「拖动之前发出的那次刷新」）不解锁 —— 那正是抽搐的
// 来源。由于任何更晚的请求都能解锁，不存在「意图永久屏蔽真值」的卡死态（即便本次下发
// 的结果被 display_host 的单结果槽合并掉）。
inline void settle(Pending& p, uint64_t result_seq) {
  if (p.active && result_seq >= p.seq) clear(p);
}

// 该显示点是否被这次在途下发覆盖（逐屏行按屏幕 index 询问；全部屏下发覆盖所有屏）。
inline bool masks(const Pending& p, int monitor_index) {
  return p.active && (p.monitor_index < 0 || p.monitor_index == monitor_index);
}

// 该显示点最终显示的值：在途意图优先，否则回落到设备真值（由调用方传入）。
inline int shown_value(const Pending& p, int fallback) {
  return p.active ? p.value : fallback;
}

}  // namespace display_intent
}  // namespace gui
