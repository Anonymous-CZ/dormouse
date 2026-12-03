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
// 授权变化后的下一次轮询才上报服务器（轮询上报的是本机当前授权）。
enum class CapGroup { Display = 0, Power, Programs, Performance, InputLock, Count };
// 该组当前是否已授权（未配对时恒 false）。
bool capability_group_enabled(CapGroup group);
// 开/关该组。危险组（Performance / InputLock）要求调用方先弹确认。
void set_capability_group(CapGroup group, bool enabled);

}  // namespace gui::cloud_link
