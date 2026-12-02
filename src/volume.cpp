// 远程主音量控制实现（WASAPI）。
#include "volume.h"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
// objbase.h：CoCreateGuid / CoTaskMemFree（会话标识由 COM 任务分配器分配，必须用
// CoTaskMemFree 回收）。WIN32_LEAN_AND_MEAN 下不保证从 windows.h 间接可见，显式引入。
#include <objbase.h>
#include <mmdeviceapi.h>
#include <endpointvolume.h>
// audiopolicy.h：IAudioSessionManager2 / IAudioSessionEnumerator / IAudioSessionControl2 /
// ISimpleAudioVolume（逐软件音量的整套接口）。audiosessiontypes.h 的 AudioSessionState
// 由它带进来。两者随系统 SDK 提供，无需额外链接库（mmdevapi 已在 CMakeLists 里）。
#include <audiopolicy.h>

namespace volume {

namespace {

// 线程级 COM 初始化 RAII：
//  - S_OK：本线程首次初始化，析构需 CoUninitialize；
//  - S_FALSE：已初始化，不重复反初始化；
//  - RPC_E_CHANGED_MODE：调用方线程已按其它模式初始化（如 MTA），
//    此时 WASAPI 仍可用（只用接口指针，不依赖套件类型），同样不反初始化。
class ScopedCom {
 public:
  ScopedCom() : hr_(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)) {}
  ~ScopedCom() {
    if (hr_ == S_OK) CoUninitialize();
  }
  ScopedCom(const ScopedCom&) = delete;
  ScopedCom& operator=(const ScopedCom&) = delete;

  bool usable() const { return SUCCEEDED(hr_) || hr_ == RPC_E_CHANGED_MODE; }

 private:
  HRESULT hr_;
};

// COM 智能指针：ReleaseAtExit 风格，避免拉 _com_ptr_t 依赖。
template <typename T>
class ComPtr {
 public:
  ComPtr() = default;
  ~ComPtr() { reset(); }
  ComPtr(const ComPtr&) = delete;
  ComPtr& operator=(const ComPtr&) = delete;

  T** operator&() {  // NOLINT：仅用于 out 参数接收
    reset();
    return &ptr_;
  }
  T* operator->() const { return ptr_; }
  T* get() const { return ptr_; }

  void reset() {
    if (ptr_) {
      ptr_->Release();
      ptr_ = nullptr;
    }
  }

 private:
  T* ptr_ = nullptr;
};

// 取默认渲染设备。失败返回 false（错误码已吞），*out 由调用方 Release。
// enumerator 是局部对象、device 交给调用方，引用计数由 ComPtr 与调用方各自负责。
bool get_default_render_device(IMMDevice** out) {
  *out = nullptr;
  ComPtr<IMMDeviceEnumerator> enumerator;
  HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                __uuidof(IMMDeviceEnumerator),
                                reinterpret_cast<void**>(&enumerator));
  if (FAILED(hr) || !enumerator.get()) return false;

  IMMDevice* device = nullptr;
  hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
  if (FAILED(hr) || !device) return false;
  *out = device;
  return true;
}

// 取默认渲染端点的 IAudioEndpointVolume；失败返回空（错误码已吞）。
bool get_endpoint_volume(IAudioEndpointVolume** out) {
  *out = nullptr;
  IMMDevice* device = nullptr;
  if (!get_default_render_device(&device)) return false;

  const HRESULT hr = device->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr,
                                      reinterpret_cast<void**>(out));
  device->Release();
  return SUCCEEDED(hr) && *out != nullptr;
}

// 取默认渲染端点的 IAudioSessionManager2；失败返回空（错误码已吞）。
bool get_session_manager(IAudioSessionManager2** out) {
  *out = nullptr;
  IMMDevice* device = nullptr;
  if (!get_default_render_device(&device)) return false;

  const HRESULT hr = device->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr,
                                      reinterpret_cast<void**>(out));
  device->Release();
  return SUCCEEDED(hr) && *out != nullptr;
}

int clamp_level(int level) { return std::clamp(level, 0, 100); }

// ───────────────────────── 音频会话（逐软件音量） ─────────────────────────

// 宽字符 → UTF-8。失败返回空串（会话 id / 进程名读不到都只是留空，由回退链兜住）。
std::string wide_to_utf8(const wchar_t* text) {
  if (text == nullptr || *text == L'\0') return {};
  const int size = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
  if (size <= 1) return {};
  std::string out(static_cast<std::size_t>(size - 1), '\0');
  WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), size, nullptr, nullptr);
  return out;
}

// 进程可执行文件名（不含目录）。取不到返回空串：调用方回退成「进程 <pid>」。
// 必须有 PROCESS_QUERY_LIMITED_INFORMATION —— 这正是「任务管理器能看到名字、
// 其它进程看不到」的分界，提权进程用 PROCESS_QUERY_INFORMATION 会被拒。
std::string process_base_name(uint32_t pid) {
  HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (process == nullptr) return {};

  wchar_t buffer[MAX_PATH] = {};
  DWORD size = static_cast<DWORD>(sizeof(buffer) / sizeof(buffer[0]));
  std::string name;
  if (QueryFullProcessImageNameW(process, 0, buffer, &size) != FALSE) {
    const std::wstring path(buffer, size);
    const std::size_t slash = path.find_last_of(L"\\/");
    name = wide_to_utf8(slash == std::wstring::npos ? path.c_str() : path.c_str() + slash + 1);
  }
  CloseHandle(process);
  return name;
}

// 会话标识。GetSessionIdentifier 用 CoTaskMemAlloc 分配，必须 CoTaskMemFree 回收。
std::string session_identifier(IAudioSessionControl2* control) {
  LPWSTR raw = nullptr;
  if (control == nullptr || FAILED(control->GetSessionIdentifier(&raw)) || raw == nullptr) {
    return {};
  }
  std::string id = wide_to_utf8(raw);
  CoTaskMemFree(raw);
  return id;
}

// 回调里可见的一条「正在发声」会话。
// audio 只在本次访问者调用内有效（枚举循环每轮结束即 Release），
// 严禁存进任何容器 / 全局 / UiState —— 所有权仍在 for_each_active_session 的 ComPtr 上。
struct ActiveSession {
  bool system_sounds = false;
  uint32_t pid = 0;  // 0 = 系统声音（其 GetProcessId 不可信）
  std::string session_id;
  ISimpleAudioVolume* audio = nullptr;
};

// 遍历默认渲染端点上的会话，跳过已结束（Expired）的那些。
// 返回 false 表示枚举本身不可用（无端点 / COM 失败）；单条会话的接口拿不到只是跳过那一条。
// visitor 返回 false 表示提前停止遍历（找目标时用）。
// 目标定位在循环内部用的是 (pid, session_id) 而不是下标：枚举顺序跨次不稳定。
//
// active_only 的取舍：
//   - 列列表（list_sessions）传 true：只列「正在发声」，与 Windows 11 音量浮层同语义；
//   - 找目标写值（set_session_*）传 false：暂停中的会话（Inactive）**照样可写**。
//     若这里也要求 Active，用户在「拖到一半程序暂停了」时会拿到「找不到会话」的假失败，
//     而这次写入本来是完全合法的。
template <typename Visitor>
bool for_each_session(IAudioSessionManager2* manager, bool active_only, Visitor&& visitor) {
  if (manager == nullptr) return false;

  // 本进程 PID：用来剔除 loopback 采集自己创建的那条会话（见 volume.h 的说明）。
  // GetCurrentProcessId 只是读 TEB/PEB，无系统调用，每轮重算一次无所谓。
  const uint32_t self_pid = GetCurrentProcessId();

  ComPtr<IAudioSessionEnumerator> enumerator;
  if (FAILED(manager->GetSessionEnumerator(&enumerator)) || !enumerator.get()) return false;

  int count = 0;
  if (FAILED(enumerator->GetCount(&count)) || count <= 0) return true;

  for (int i = 0; i < count; ++i) {
    ComPtr<IAudioSessionControl> base;
    if (FAILED(enumerator->GetSession(i, &base)) || !base.get()) continue;

    ComPtr<IAudioSessionControl2> control;
    if (FAILED(base->QueryInterface(__uuidof(IAudioSessionControl2),
                                    reinterpret_cast<void**>(&control))) ||
        !control.get()) {
      continue;  // 会话控制接口拿不到：跳过这一条，不因单条失败放弃整轮
    }

    AudioSessionState state = AudioSessionStateExpired;
    if (FAILED(control->GetState(&state)) || state == AudioSessionStateExpired) continue;
    if (active_only && state != AudioSessionStateActive) continue;

    ActiveSession session;
    session.system_sounds = control->IsSystemSoundsSession() == S_OK;
    if (!session.system_sounds) {
      DWORD pid = 0;
      if (FAILED(control->GetProcessId(&pid)) || pid == 0) continue;  // 拿不到属主：无法定位
      session.pid = pid;
    }
    // 本进程自己的会话：WASAPI loopback 采集会在默认渲染端点上留下这么一条（Windows 把它
    // 列进音量混音器）。它不出声、写它也与听到的内容无关，因此枚举/读取/写入一律跳过 ——
    // 一处收口，三个入口（list_sessions / get_session / set_session_*）同时干净。
    if (!session.system_sounds && session.pid == self_pid) continue;
    session.session_id = session_identifier(control.get());

    ComPtr<ISimpleAudioVolume> audio;
    if (FAILED(control->QueryInterface(__uuidof(ISimpleAudioVolume),
                                       reinterpret_cast<void**>(&audio))) ||
        !audio.get()) {
      continue;
    }
    session.audio = audio.get();

    const bool keep_going = visitor(session);
    // 每轮结束即析构：两个 ComPtr 在这里各 Release 一次，会话接口不留到循环外。
    if (!keep_going) return true;
  }
  return true;
}

// 目标匹配规则（与 volume.h 的契约一致）：
//   - pid == 0：系统声音会话。它的 GetProcessId 不可信（枚举时报的是调用方进程），
//     因此按标志匹配；实测它的 session_id 是可读的（形如
//     "{0.0.0.00000000}.{...}|#SystemSounds"），所以能对上 id 时仍要求一致 ——
//     这一层是防呆，避免将来 id 读成空串时把系统声音当成「谁都能匹配」的目标。
//   - 其余：按 pid 精确匹配；session_id 读不到（空）时退化为「该进程的第一条在用会话」，
//     宁可把同一进程的多条会话当成同一条，也不要让「id 读不到」变成「拖了没反应」。
bool session_matches(const ActiveSession& session, uint32_t pid, const std::string& id) {
  if (pid == 0) return session.system_sounds && (id.empty() || session.session_id == id);
  if (session.pid != pid) return false;
  return id.empty() || session.session_id == id;
}

}  // namespace

bool get_master_volume(int& level, bool& muted) {
  ScopedCom com;
  if (!com.usable()) return false;
  IAudioEndpointVolume* endpoint = nullptr;
  if (!get_endpoint_volume(&endpoint)) return false;

  BOOL bool_mute = FALSE;
  float scalar = 0.0f;
  const HRESULT hr_mute = endpoint->GetMute(&bool_mute);
  const HRESULT hr_vol = endpoint->GetMasterVolumeLevelScalar(&scalar);
  endpoint->Release();

  if (FAILED(hr_mute) || FAILED(hr_vol)) return false;
  level = static_cast<int>(scalar * 100.0f + 0.5f);
  muted = bool_mute != FALSE;
  return true;
}

bool set_master_volume(int level) {
  ScopedCom com;
  if (!com.usable()) return false;
  IAudioEndpointVolume* endpoint = nullptr;
  if (!get_endpoint_volume(&endpoint)) return false;

  // 每次调用记录新的事件上下文 GUID，便于音量混音器里区分本程序发出的变更。
  GUID event_ctx{};
  CoCreateGuid(&event_ctx);
  const HRESULT hr =
      endpoint->SetMasterVolumeLevelScalar(clamp_level(level) / 100.0f, &event_ctx);
  endpoint->Release();
  return SUCCEEDED(hr);
}

bool step_master_volume(int delta) {
  int level = 0;
  bool muted = false;
  if (!get_master_volume(level, muted)) return false;
  return set_master_volume(level + delta);
}

bool set_master_mute(bool mute) {
  ScopedCom com;
  if (!com.usable()) return false;
  IAudioEndpointVolume* endpoint = nullptr;
  if (!get_endpoint_volume(&endpoint)) return false;

  GUID event_ctx{};
  CoCreateGuid(&event_ctx);
  const HRESULT hr = endpoint->SetMute(mute ? TRUE : FALSE, &event_ctx);
  endpoint->Release();
  return SUCCEEDED(hr);
}

bool toggle_master_mute() {
  int level = 0;
  bool muted = false;
  if (!get_master_volume(level, muted)) return false;
  return set_master_mute(!muted);
}

std::string default_render_device_id() {
  ScopedCom com;
  if (!com.usable()) return {};

  ComPtr<IMMDeviceEnumerator> enumerator;
  if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                              __uuidof(IMMDeviceEnumerator),
                              reinterpret_cast<void**>(&enumerator))) ||
      !enumerator.get()) {
    return {};
  }
  IMMDevice* device = nullptr;
  if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device)) || device == nullptr) {
    return {};
  }
  // 设备 ID 由 COM 任务分配器分配，必须用 CoTaskMemFree 回收（与 session_identifier 同一约定）。
  LPWSTR raw = nullptr;
  std::string id;
  if (SUCCEEDED(device->GetId(&raw)) && raw != nullptr) {
    id = wide_to_utf8(raw);
    CoTaskMemFree(raw);
  }
  device->Release();
  return id;
}

std::vector<SessionInfo> list_sessions(bool* ok) {
  if (ok != nullptr) *ok = false;
  std::vector<SessionInfo> sessions;
  ScopedCom com;
  if (!com.usable()) return sessions;

  ComPtr<IAudioSessionManager2> manager;
  if (!get_session_manager(&manager)) return sessions;
  // 能走到这里说明端点与会话管理器都拿到了：此后「列表为空」是「确实没有程序在发声」，
  // 与「枚举失败」是两回事（调用方的空态文案不同）。
  if (ok != nullptr) *ok = true;

  // 单条会话读不到音量就跳过那条（历史上会读到尚未初始化的会话），
  // 不因一条失败把整个列表清空。active_only = true：只列正在发声的。
  for_each_session(manager.get(), true, [&sessions](const ActiveSession& session) {
    SessionInfo info;
    info.session_id = session.session_id;
    info.pid = session.pid;
    info.system_sounds = session.system_sounds;
    if (info.system_sounds) {
      info.name = "系统声音";
    } else {
      info.name = process_base_name(info.pid);
      if (info.name.empty()) info.name = "进程 " + std::to_string(info.pid);
    }

    float scalar = 0.0f;
    if (FAILED(session.audio->GetMasterVolume(&scalar))) return true;  // 跳过这一条
    info.volume = clamp_level(static_cast<int>(scalar * 100.0f + 0.5f));

    BOOL muted = FALSE;
    // 静音读失败不算这条会话不可用：音量仍然可调，按「未静音」展示。
    info.muted = SUCCEEDED(session.audio->GetMute(&muted)) && muted != FALSE;

    sessions.push_back(std::move(info));
    return true;
  });

  // 排序放最后统一做：枚举顺序不可依赖，行序必须只由数据本身决定
  // （否则每次刷新列表都在跳，鼠标下的那一行会换人）。
  std::sort(sessions.begin(), sessions.end(), session_display_less);
  return sessions;
}

bool get_session(uint32_t pid, const std::string& session_id, SessionInfo& out) {
  ScopedCom com;
  if (!com.usable()) return false;

  ComPtr<IAudioSessionManager2> manager;
  if (!get_session_manager(&manager)) return false;

  bool found = false;
  // active_only = false：暂停中的会话也要能回读（它的值仍然有效，下次一播放就是这个音量）。
  for_each_session(manager.get(), false,
                   [&found, &session_id, &out, pid](const ActiveSession& session) {
                     if (!session_matches(session, pid, session_id)) return true;

                     SessionInfo info;
                     info.session_id = session.session_id;
                     info.pid = session.pid;
                     info.system_sounds = session.system_sounds;
                     if (info.system_sounds) {
                       info.name = "系统声音";
                     } else {
                       info.name = process_base_name(info.pid);
                       if (info.name.empty()) info.name = "进程 " + std::to_string(info.pid);
                     }

                     float scalar = 0.0f;
                     if (FAILED(session.audio->GetMasterVolume(&scalar))) return false;
                     info.volume = clamp_level(static_cast<int>(scalar * 100.0f + 0.5f));

                     BOOL muted = FALSE;
                     info.muted = SUCCEEDED(session.audio->GetMute(&muted)) && muted != FALSE;

                     out = std::move(info);
                     found = true;
                     return false;  // 已定位，停止遍历
                   });
  return found;
}

bool set_session_volume(uint32_t pid, const std::string& session_id, int level) {
  ScopedCom com;
  if (!com.usable()) return false;

  ComPtr<IAudioSessionManager2> manager;
  if (!get_session_manager(&manager)) return false;

  bool applied = false;
  for_each_session(manager.get(), false,
                   [&applied, &session_id, pid, level](const ActiveSession& session) {
                     if (!session_matches(session, pid, session_id)) return true;
                     // 每次写入用新的上下文 GUID：音量混音器里能区分「谁改的」，
                     // 也避免设备把同值重复写入当成同一事件而忽略。
                     GUID event_ctx{};
                     CoCreateGuid(&event_ctx);
                     const float scalar = static_cast<float>(clamp_level(level)) / 100.0f;
                     applied = SUCCEEDED(session.audio->SetMasterVolume(scalar, &event_ctx));
                     return false;  // 已定位，停止遍历
                   });
  return applied;
}

bool set_session_mute(uint32_t pid, const std::string& session_id, bool mute) {
  ScopedCom com;
  if (!com.usable()) return false;

  ComPtr<IAudioSessionManager2> manager;
  if (!get_session_manager(&manager)) return false;

  bool applied = false;
  for_each_session(manager.get(), false,
                   [&applied, &session_id, pid, mute](const ActiveSession& session) {
                     if (!session_matches(session, pid, session_id)) return true;
                     GUID event_ctx{};
                     CoCreateGuid(&event_ctx);
                     applied = SUCCEEDED(session.audio->SetMute(mute ? TRUE : FALSE, &event_ctx));
                     return false;
                   });
  return applied;
}

}  // namespace volume
