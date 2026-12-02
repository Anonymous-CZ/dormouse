// 软件控制页启停结果的播报文案（纯映射，便于单测）。
//
// 刻意用 program_host 对外那套字符串契约（status / mode）而不是
// program_control::StopMode：本头不依赖 windows.h / GDI+，可独立单测，
// 而「超时/中断不得播报成软件已关闭」这条契约恰好在截图上很难回归。
#pragma once

#include <string>

#include "gui/theme.h"

namespace gui {

struct ProgramToast {
  const char* text = "";
  Tone tone = Tone::Neutral;
};

// 启动结果。status 取自 program_host 的对外契约：
// ok / launch_failed / program_not_authorized（其余一律按失败处理）。
inline ProgramToast program_start_toast(const std::string& status) {
  if (status == "ok") return {"软件已启动", Tone::Success};
  if (status == "program_not_authorized") return {"软件未启用或不存在", Tone::Danger};
  return {"软件启动失败", Tone::Danger};
}

// 停止结果。status: ok / not_found / program_not_authorized；
// mode: graceful / forced / timed_out / aborted / none。
//
// 关键契约：mode == "timed_out"（已发出 WM_CLOSE 但进程仍在运行）绝不能播报成
// 「软件已关闭」—— 旧实现把超时也算 graceful，用户看到的就是假成功。
// forced 用 Caution 而非 Success：进程是被强杀的，应用可能丢了未保存的数据。
inline ProgramToast program_stop_toast(const std::string& status, const std::string& mode) {
  if (status == "program_not_authorized") return {"软件未启用或不存在", Tone::Danger};
  if (status == "not_found" || mode == "none") return {"没有正在运行的实例", Tone::Caution};
  if (mode == "timed_out") return {"已请求关闭，但软件仍在运行", Tone::Caution};
  if (mode == "aborted") return {"关闭等待已中断，软件可能仍在运行", Tone::Caution};
  if (mode == "forced") return {"软件未响应，已强制结束", Tone::Caution};
  if (mode == "graceful") return {"软件已关闭", Tone::Success};
  return {"软件关闭失败", Tone::Danger};
}

}  // namespace gui
