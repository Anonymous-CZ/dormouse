// 远程主音量控制（WASAPI IAudioEndpointVolume）。
//
// 设计要点：
//  - 只操作默认音频端点（渲染设备）的主音量标量（0.0~1.0）与静音；
//  - COM 初始化由 ScopedCom RAII 兜底：UI 线程已在 window.cpp 统一初始化 STA，
//    非 UI 线程调用也能工作（S_FALSE / RPC_E_CHANGED_MODE 均正确处理，不重复反初始化）；
//  - 无音频设备 / COM 不可用时安全降级返回 false，由调用方回执 unavailable。
#pragma once

#include <cctype>
#include <cstdint>
#include <string>
#include <vector>

namespace volume {

// 读取主音量（0~100）与静音状态。任一读取失败返回 false。
bool get_master_volume(int& level, bool& muted);

// 设置主音量绝对值（0~100，内部 clamp）。
bool set_master_volume(int level);

// 相对调整主音量（delta 可为负，结果 clamp 到 0~100）。
bool step_master_volume(int delta);

// 设置静音状态；当前音量不变。
bool set_master_mute(bool mute);

// 默认渲染端点的**设备 ID**（形如 `{0.0.0.00000000}.{guid}`；取不到返回空串）。
// 用途只有一个：判断「默认播放设备有没有被换掉」。页面上的主音量与会话列表都属于某台具体
// 设备，被换掉之后旧真值就必须立刻作废 —— 否则用户切换扬声器后看到的还是上一台的音量，
// 直到手点「刷新」。刻意返回 ID 而不是指针：调用方（工作线程）不需要持有 COM 对象。
std::string default_render_device_id();

// 切换静音。返回切换后的静音状态（读取失败返回 false 前不修改）。
bool toggle_master_mute();

// ── 音频会话（逐软件音量）──
//
// 与上面的主音量（IAudioEndpointVolume）并列的第二套能力：枚举默认渲染端点上
// 「正在发声」的会话（每个进程一条），并单独调整某一条的音量与静音。
//
// 只列 AudioSessionStateActive（正在出声），与 Windows 11 音量浮层同一语义 ——
// 列表回答的是「现在谁在响」。Inactive（有会话但当前没播，例如暂停中的播放器）
// 不列出：拖到一半行突然消失，比「要多开一次播放器才能调」更恼人。
//
// 目标定位一律用 (pid, session_id) 而不是枚举下标：IAudioSessionEnumerator 的
// 顺序不保证跨次稳定，按下标下发会写到别的程序上。
//
// **本进程自己的会话一律排除**（枚举、读取、写入三处都在 for_each_session 里统一跳过）：
// WASAPI loopback 采集会在默认渲染端点上创建一个属于采集进程的会话，Windows 会把它列进
// 音量混音器。不过滤的话「软件音量」列表里会出现 hibernate-ctl.exe 自己（它根本不发声，
// 用户拖它也没反应），限幅层也会把它当成一个可压的「正在发声的程序」去写它的音量。
struct SessionInfo {
  std::string session_id;  // IAudioSessionControl2::GetSessionIdentifier（UTF-8；读不到时为空）
  std::string name;        // 进程可执行文件名；读不到回退「进程 <pid>」；系统声音为「系统声音」
  uint32_t pid = 0;        // 0 = 系统声音会话（其 GetProcessId 不可信，恒置 0）
  bool system_sounds = false;
  int volume = 0;  // 0~100（由设备的 0.0~1.0 标量四舍五入而来）
  bool muted = false;
};

// 名字的不区分大小写比较（返回 -1/0/1）。刻意不用 <cctype> 之外的 locale 设施：
// 会话名是 ASCII 的 exe 文件名，逐字节比就够了，也不能让经典 locale 之外的
// 设置影响排序（否则不同机器上行序会不一致）。
inline int compare_name_no_case(const std::string& a, const std::string& b) {
  const std::size_t n = a.size() < b.size() ? a.size() : b.size();
  for (std::size_t i = 0; i < n; ++i) {
    const int left = std::tolower(static_cast<unsigned char>(a[i]));
    const int right = std::tolower(static_cast<unsigned char>(b[i]));
    if (left != right) return left < right ? -1 : 1;
  }
  if (a.size() == b.size()) return 0;
  return a.size() < b.size() ? -1 : 1;
}

// 展示顺序（纯函数，独立单测）：按名字不区分大小写升序，同名再按 pid、会话 id；
// 系统声音恒排最后（它是兜底项，混在具体程序中间会让人找不着）。
inline bool session_display_less(const SessionInfo& a, const SessionInfo& b) {
  if (a.system_sounds != b.system_sounds) return !a.system_sounds;
  const int by_name = compare_name_no_case(a.name, b.name);
  if (by_name != 0) return by_name < 0;
  if (a.pid != b.pid) return a.pid < b.pid;
  return a.session_id < b.session_id;
}

// 枚举「正在发声」的会话（已按 session_display_less 排序）。
// 无音频端点 / COM 不可用 / 枚举失败一律返回空列表，由调用方按空态展示；
// ok != nullptr 时额外回填「枚举本身是否成功」，供需要区分「枚举失败」与
// 「当前确实没有程序在发声」的调用方使用（不给就是空列表，两种情况一视同仁）。
std::vector<SessionInfo> list_sessions(bool* ok = nullptr);

// 读取单条会话的真值（音量 / 静音 / 名称）。会话已结束 / 找不到返回 false。
// 写入后回读它，界面才能显示设备吸附后的实际值（与主音量「写完回读」同一理由）。
bool get_session(uint32_t pid, const std::string& session_id, SessionInfo& out);

// 按 (pid, session_id) 精确定位后写值。
// session_id 为空时退化为「该进程的第一条在用会话」。
//
// 注意 pid == 0 是一个**有语义的值**（系统声音会话，它的 GetProcessId 不可信，枚举时
// 一律按 0 上报），不是「无效 / 不知道目标」的占位值：传 0 会命中系统声音会话并真的改它。
// 目标无效时请自行判空返回，不要拿 0 当兜底。
//
// 会话已结束 / 找不到 / 写入失败返回 false（调用方据此提示「该程序已停止播放声音」）。
bool set_session_volume(uint32_t pid, const std::string& session_id, int level);
bool set_session_mute(uint32_t pid, const std::string& session_id, bool mute);

}  // namespace volume
