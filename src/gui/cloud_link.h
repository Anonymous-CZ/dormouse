#pragma once

#include <windows.h>
#include <string>
#include "gui/ui_state.h"

namespace gui::cloud_link {

void pair_from_clipboard(HWND owner);
void disable();
std::string status_text();
void cloud_worker(UiState& state);

}  // namespace gui::cloud_link
