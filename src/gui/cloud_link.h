#pragma once

#include <windows.h>
#include <string>
#include "gui/ui_state.h"

namespace gui::cloud_link {

void pair_from_clipboard(HWND owner);
void disable();
std::string status_text();
void cloud_worker(UiState& state);

// ── 远控能力组（设置页按组开关）──
// 能力组 → 命令列表。顺序与数据库 check_caps 的固定顺序一致；开关一次整组生效，
// 切换后会立刻唤醒轮询上报（轮询上报的是本机当前授权）。
// 只有**客户端真正实现并能执行**的命令才允许出现在这里：声明了却不能执行的组，
// 会让网页端拿到授权后下发必失败的命令，用户看到的就是「开关开了却什么都不生效」。
// 高温守卫 / 结束进程 / 键鼠锁定三条尚未实现，等实现后连同迁移一起放开。
enum class CapGroup { Display = 0, Power, Programs, Count };
// 该组当前是否已授权（未配对时恒 false）。
bool capability_group_enabled(CapGroup group);
// 开/关该组。
void set_capability_group(CapGroup group, bool enabled);

}  // namespace gui::cloud_link
