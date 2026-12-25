#pragma once

#include <stop_token>
#include <windows.h>
#include <string>
#include "gui/ui_state.h"

namespace gui::cloud_link {

void pair_from_clipboard(HWND owner);
void disable();
std::string status_text();
void cloud_worker(UiState& state, std::stop_token stop_token);

// 云端线程的资源占用采样（设置页「远程能力」的占用展示行）。
// CPU 是该线程的累计 CPU 时间（GetThreadTimes，内核 + 用户，秒）；
// 内存取**进程工作集**（GetProcessMemoryInfo）—— 线程本身不单独记账，它与 UI /
// 采样线程共享同一份地址空间，工作集是「该线程可能占用」的上界口径。
struct ThreadUsage {
  bool has_thread = false;  // 云端线程已启动（句柄有效）
  double cpu_sec = 0.0;     // 累计 CPU 秒
  double mem_mb = 0.0;      // 进程工作集 MB
};
ThreadUsage thread_usage();

// 远控是否处于活跃态（已配对且至少一条能力已授权）。能力全关或未配对时云端线程
// 不做任何网络调用 —— 设置页占用行据此显示「远程未启用」，与能力开关实时同步。
bool remote_active();

// ── 远控能力组（设置页按组开关）──
// 能力组 → 命令列表。顺序与数据库 check_caps 的固定顺序一致；开关一次整组生效，
// 切换后会立刻唤醒轮询上报（轮询上报的是本机当前授权）。
// 只有**客户端真正实现并能执行**的命令才允许出现在这里：声明了却不能执行的组，
// 会让网页端拿到授权后下发必失败的命令，用户看到的就是「开关开了却什么都不生效」。
// Performance / InputLock 是危险组，开启前须由调用方弹确认（commands.cpp）。
enum class CapGroup { Display = 0, Power, Programs, Performance, InputLock, Count };
// 该组当前是否已授权（未配对时恒 false）。
bool capability_group_enabled(CapGroup group);
// 开/关该组。未配对时只写状态提示、不落盘（没有凭据可上报）。
void set_capability_group(CapGroup group, bool enabled);
// 是否已完成配对。未配对时能力开关无处上报，设置页应直接标为不可用并给出提示，
// 而不是让用户点完发现开关弹回去。
bool paired();

}  // namespace gui::cloud_link
