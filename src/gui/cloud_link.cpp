#include "gui/cloud_link.h"

#include <wincrypt.h>
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <limits>
#include <mutex>
#include <string>
#include <utility>

#include "config_store.h"
#include "device_auth.h"
#include "display.h"
#include "gui/display_host.h"
#include "gui/remote_dispatch.h"
#include "gui/runtime.h"
#include "http_client.h"
#include "version.h"
#include "volume.h"

namespace gui::cloud_link {
namespace {
using Json = nlohmann::json;
std::mutex state_mutex;
Json session;
std::string pending_pair;
std::string status = "远程控制已关闭";
uint64_t generation = 0;
bool initialized = false;
// 设置页刚改过能力、还没被云端确认。下一次 poll 的结果决定是提示「已同步」还是
// 把云端拒绝的原因显示出来 —— 静默失败会让开关看起来「点了没反应」。
bool caps_pending = false;

std::wstring state_path() { return config_store::data_file_path(L"dormouse-remote-v2.dpapi"); }

// 本机已授权的命令（设置页按组开关）。顺序与数据库 check_caps 的固定顺序一致，
// 避免每次轮询都把能力重写一遍并取消在途命令。
const char* const kVolumeCaps[] = {"volume_set", "volume_step", "volume_mute"};

// 读取会话里的授权列表；旧会话（3.25，只有 volume_set）升级后只保留音量族三条，
// 显示、电源、软件、性能、输入锁都必须在设置页单独打开。
Json caps_of(const Json& value) {
  if (value.is_object() && value.contains("caps") && value.at("caps").is_array()) {
    return value.at("caps");
  }
  return Json::array({kVolumeCaps[0], kVolumeCaps[1], kVolumeCaps[2]});
}

struct ProtectedBlob {
  DATA_BLOB blob{};
  ~ProtectedBlob() {
    if (blob.pbData) {
      SecureZeroMemory(blob.pbData, blob.cbData);
      LocalFree(blob.pbData);
    }
  }
};

bool save(const Json& value) {
  std::string plain = value.dump();
  if (plain.size() > 1024 * 1024) return false;
  DATA_BLOB input{static_cast<DWORD>(plain.size()), reinterpret_cast<BYTE*>(plain.data())};
  ProtectedBlob output;
  const bool ok = CryptProtectData(&input, L"Dormouse", nullptr, nullptr, nullptr,
                                   CRYPTPROTECT_UI_FORBIDDEN, &output.blob) != FALSE;
  SecureZeroMemory(plain.data(), plain.size());
  if (!ok) return false;
  const std::string blob(reinterpret_cast<char*>(output.blob.pbData), output.blob.cbData);
  return config_store::write_text_file_atomic(state_path(), blob);
}

void initialize_locked() {
  if (initialized) return;
  initialized = true;
  auto data = config_store::read_text_file(state_path());
  if (data.empty() || data.size() > 2 * 1024 * 1024) return;
  DATA_BLOB input{static_cast<DWORD>(data.size()), reinterpret_cast<BYTE*>(data.data())};
  ProtectedBlob output;
  if (!CryptUnprotectData(&input, nullptr, nullptr, nullptr, nullptr,
                          CRYPTPROTECT_UI_FORBIDDEN, &output.blob)) return;
  Json value = Json::parse(output.blob.pbData, output.blob.pbData + output.blob.cbData, nullptr, false);
  if (!value.is_object() || !value.contains("endpoint") || value["endpoint"] != DORMOUSE_SUPABASE_URL ||
      !value.contains("id") || !value["id"].is_string() ||
      !value.contains("token") || !value["token"].is_string() ||
      !value.contains("receipts") || !value["receipts"].is_object()) return;
  if (!value.contains("caps")) value["caps"] = caps_of(value);  // 升级后首次保存写回凭据
  session = std::move(value);
  status = "已配对 · 允许远程音量";
  device_auth::set_cloud_state(device_auth::CloudState::Claimed);
}

void set_status(const std::string& text) {
  status = text;
  runtime::invalidate();
}

std::string clipboard_token(HWND owner) {
  if (!OpenClipboard(owner)) return {};
  const HANDLE handle = GetClipboardData(CF_UNICODETEXT);
  const auto* text = handle ? static_cast<const wchar_t*>(GlobalLock(handle)) : nullptr;
  std::string result;
  if (text) {
    if (GlobalSize(handle) >= 65 * sizeof(wchar_t) && text[64] == L'\0') {
      for (size_t i = 0; i < 64; ++i) {
        const wchar_t c = text[i];
        if (!((c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f'))) break;
        result.push_back(static_cast<char>(c));
      }
      if (result.size() != 64) result.clear();
    }
    GlobalUnlock(handle);
  }
  CloseClipboard();
  return result;
}

int64_t now_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count();
}

// PostgREST emits UTC with Z or +00:00, with optional fractional seconds.
int64_t expiry_ms(const Json& input) {
  if (!input.is_string()) return 0;
  const auto text = input.get<std::string>();
  if (text.size() < 20 || text[4] != '-' || text[7] != '-' || text[10] != 'T' ||
      text[13] != ':' || text[16] != ':') return 0;
  auto number = [&](size_t pos, size_t n) {
    int value = 0;
    for (size_t end = pos + n; pos < end; ++pos) {
      if (text[pos] < '0' || text[pos] > '9') return -10000;
      value = value * 10 + text[pos] - '0';
    }
    return value;
  };
  SYSTEMTIME utc{};
  utc.wYear = static_cast<WORD>(number(0, 4));
  utc.wMonth = static_cast<WORD>(number(5, 2));
  utc.wDay = static_cast<WORD>(number(8, 2));
  utc.wHour = static_cast<WORD>(number(11, 2));
  utc.wMinute = static_cast<WORD>(number(14, 2));
  utc.wSecond = static_cast<WORD>(number(17, 2));
  size_t pos = 19;
  if (text[pos] == '.') {
    size_t first = ++pos;
    for (; pos < text.size() && text[pos] >= '0' && text[pos] <= '9'; ++pos) {
      size_t digit = pos - first;
      if (digit < 3) utc.wMilliseconds += static_cast<WORD>((text[pos] - '0') * (digit == 0 ? 100 : digit == 1 ? 10 : 1));
    }
    if (first == pos) return 0;
  }
  if (text.substr(pos) != "Z" && text.substr(pos) != "+00:00") return 0;
  FILETIME ft{};
  if (!SystemTimeToFileTime(&utc, &ft)) return 0;
  const auto ticks = (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
  return static_cast<int64_t>(ticks / 10000) - 11644473600000LL;
}

bool current(uint64_t epoch) { return runtime::running.load() && generation == epoch; }

void cycle() {
  uint64_t epoch;
  std::string pairing;
  Json auth;
  std::string ack_id, ack_status;
  {
    std::lock_guard<std::mutex> lock(state_mutex);
    initialize_locked();
    epoch = generation;
    pairing.swap(pending_pair);
    if (pairing.empty()) {
      if (session.is_null()) return;
      auth = {{"p_device_id", session.at("id")}, {"p_device_token", session.at("token")}};
      auto& receipts = session.at("receipts");
      const auto now = now_ms();
      auto next = session;
      auto& retained = next.at("receipts");
      for (auto it = retained.begin(); it != retained.end();) {
        if (it.value().at("sent") == true && it.value().at("expires") <= now) it = retained.erase(it);
        else ++it;
      }
      if (retained.size() != receipts.size() && save(next)) session = std::move(next);
      int64_t earliest = (std::numeric_limits<int64_t>::max)();
      for (const auto& item : session.at("receipts").items()) {
        int64_t retry_at = item.value().value("retry_at", int64_t{0});
        if (item.value().at("sent") == false && retry_at <= now && retry_at < earliest) {
          earliest = retry_at;
          ack_id = item.key();
          ack_status = item.value().at("status").get<std::string>();
        }
      }
    }
  }
  Json reply;
  if (!pairing.empty()) {
    // 配对只声明音量族；其余能力由设置页单独打开后随下一次轮询上报。
    Json claim = {{"p_pairing_token", pairing}, {"p_capabilities", Json::array({"volume_set"})}};
    bool ok = http_client::device_rpc("claim_pairing_v2", claim, reply);
    std::lock_guard<std::mutex> lock(state_mutex);
    if (!current(epoch)) return;
    if (!ok || !reply.is_object() || !reply.contains("device_id") || !reply["device_id"].is_string() ||
        !reply.contains("device_token") || !reply["device_token"].is_string() ||
        reply["device_id"].get_ref<const std::string&>().empty() || reply["device_token"].get_ref<const std::string&>().empty()) {
      set_status("配对失败，请在网页获取新的配对码");
      return;
    }
    Json next = {{"endpoint", DORMOUSE_SUPABASE_URL}, {"id", reply["device_id"]},
                 {"token", reply["device_token"]}, {"receipts", Json::object()},
                 {"caps", Json::array({"volume_set"})}};
    if (!save(next)) { set_status("无法保存配对凭据，远程已关闭"); return; }
    session = std::move(next);
    device_auth::set_cloud_state(device_auth::CloudState::Claimed);
    set_status("已配对 · 仅允许绝对音量");
    return;
  }
  if (!ack_id.empty()) {
    auto request = auth;
    request["p_command_id"] = ack_id;
    request["p_status"] = ack_status;
    std::lock_guard<std::mutex> lock(state_mutex);
    if (session.is_object() && session.contains("receipts") &&
        session.at("receipts").contains(ack_id) && session.at("receipts").at(ack_id).contains("result")) {
      request["p_result"] = session.at("receipts").at(ack_id).at("result");
    }
    bool confirmed = http_client::device_rpc("ack_command_v2", request, reply) &&
                     http_client::confirms_receipt(reply, ack_id);
    if (!current(epoch)) return;
    auto next = session;
    auto& receipt = next["receipts"][ack_id];
    if (confirmed) receipt["sent"] = true;
    else {
      const int delay = (std::min)(receipt.value("delay", 5) * 2, 900);
      receipt["delay"] = delay;
      receipt["retry_at"] = now_ms() + delay * 1000;
    }
    if (save(next)) session = std::move(next);
  }
  {
    std::lock_guard<std::mutex> lock(state_mutex);
    auth["p_capabilities"] = caps_of(session);
  }
  std::string poll_error;
  if (!http_client::device_rpc("poll_command_v2", auth, reply, &poll_error)) {
    // 云端会整条拒绝这次轮询（例如上报的能力里有一条不在 check_caps 白名单，
    // 数据库直接抛 invalid capabilities）。静默放弃会让设置页停在「正在同步」，
    // 而网页端永远拿不到授权 —— 必须把原因摆到界面上。
    std::lock_guard<std::mutex> lock(state_mutex);
    if (!current(epoch)) return;
    if (caps_pending) {
      std::string reason = poll_error.empty() ? "云端无响应" : poll_error;
      if (reason.size() > 140) reason = reason.substr(0, 140) + "…";
      set_status("远程能力同步失败：" + reason);
    }
    return;
  }
  {
    std::lock_guard<std::mutex> lock(state_mutex);
    if (!current(epoch)) return;
    if (caps_pending) {
      caps_pending = false;
      set_status("远程能力已同步到云端");
    }
  }
  if (!reply.is_object()) return;  // 无待取命令（poll 正常返回 null）
  std::lock_guard<std::mutex> lock(state_mutex);
  if (!current(epoch)) return;
  const std::string id = reply.value("command_id", "");
  if (id.empty() || id.size() > 128 || !reply.contains("expires_at")) return;
  const int64_t expires = expiry_ms(reply["expires_at"]);
  // 音量族在轮询线程同步执行（调用快，不碰 UI）；显示族入队 display_host 工作线程
  // （DDC/CI 单屏可阻塞数百毫秒），轮询线程有界等结果 —— 慢调用不占轮询线程，
  // 但回执仍需同步落盘。
  // 显示族：入队 display_host 工作线程（DDC/CI 单屏可阻塞数百毫秒），轮询线程有界
  // 等结果 —— 慢调用不占轮询线程，但回执仍需同步落盘。
  const auto wait_display = [](Json& out) -> bool {
    const int64_t deadline = now_ms() + 8000;
    while (now_ms() < deadline) {
      display_host::Snapshot snap;
      if (!display_host::take(snap)) { Sleep(50); continue; }
      if (snap.ok) {
        if (snap.has_monitors) out["monitors"] = display::monitors_to_json(snap.monitors);
        if (snap.has_diagnose) {
          out["idle_ms"] = snap.idle_ms;
          out["requests"] = snap.diagnose_requests;
        }
      } else {
        out["reason"] = snap.error.empty() ? "failed" : snap.error;
      }
      return snap.ok;
    }
    out["reason"] = "display_timeout";
    return false;
  };
  const auto exec = [&](const remote::Parsed& p, Json& out) -> bool {
    switch (p.action) {
      case remote::Action::VolumeSet: return volume::set_master_volume(p.level);
      case remote::Action::VolumeStep: return volume::step_master_volume(p.delta);
      case remote::Action::VolumeMute:
        return p.mute_set ? volume::set_master_mute(p.mute) : volume::toggle_master_mute();
      case remote::Action::MonitorOff:
        display_host::request_apply(display_host::ReqKind::MonitorOff, 0);
        return wait_display(out);
      case remote::Action::MonitorOn:
        display_host::request_apply(display_host::ReqKind::MonitorOn, 0);
        return wait_display(out);
      case remote::Action::SetBrightness:
        display_host::request_apply(display_host::ReqKind::SetBrightness, p.level, p.monitor_index);
        return wait_display(out);
      case remote::Action::GetBrightness:
        display_host::request_refresh();
        return wait_display(out);
      case remote::Action::DiagnosePower:
        display_host::request_apply(display_host::ReqKind::Diagnose, 0);
        return wait_display(out);
      case remote::Action::Hibernate:
      case remote::Action::Sleep: {
        // 倒计时投到 UI 线程（begin_power_countdown 需要 UiState）。
        // 回执在投递时即记 succeeded（倒计时开始 = 成功），不等到真正睡眠。
        // 不需要等事件：纯投递，UI 线程自行处理并清理事件句柄。
        struct PowerReq { remote::Parsed p; Json result; HANDLE event; bool ok; };
        auto* req = new PowerReq{p, Json::object(), CreateEventW(nullptr, TRUE, FALSE, nullptr), false};
        if (const HWND hwnd = runtime::main_hwnd.load(std::memory_order_relaxed)) {
          PostMessageW(hwnd, kMsgRemoteCmd, reinterpret_cast<WPARAM>(req), 0);
          return true;
        }
        CloseHandle(req->event);
        delete req;
        out["reason"] = "ui_unavailable";
        return false;
      }
      case remote::Action::StatusRefresh:
        return true;  // 状态刷新无副作用，快照通过上报链路读取
      case remote::Action::Wake:
      case remote::Action::ScheduleCreate:
      case remote::Action::ScheduleCancel:
      case remote::Action::SetWakeKeepAwake: {
        // 计划与唤醒命令需要 SchedulerApp（UI 线程独占）。PostMessage + 有界等结果。
        struct PowerReq { remote::Parsed p; Json result; HANDLE event; bool ok; };
        auto* req = new PowerReq{p, Json::object(), CreateEventW(nullptr, TRUE, FALSE, nullptr), false};
        if (const HWND hwnd = runtime::main_hwnd.load(std::memory_order_relaxed)) {
          PostMessageW(hwnd, kMsgRemoteCmd, reinterpret_cast<WPARAM>(req), 0);
          const int64_t deadline = now_ms() + 8000;
          while (now_ms() < deadline) {
            const DWORD w = WaitForSingleObject(req->event, 50);
            if (w == WAIT_OBJECT_0) {
              out = std::move(req->result);
              const bool ok = req->ok;
              CloseHandle(req->event);
              delete req;
              return ok;
            }
          }
          out["reason"] = "ui_timeout";
          CloseHandle(req->event);
          delete req;
          return false;
        }
        out["reason"] = "ui_unavailable";
        CloseHandle(req->event);
        delete req;
        return false;
      }
      case remote::Action::ProgramStart:
      case remote::Action::ProgramStop:
      case remote::Action::ProgramScheduleUpsert:
      case remote::Action::ProgramScheduleDelete:
      case remote::Action::ProgramConfigUpsert:
      case remote::Action::ProgramConfigDelete: {
        // 软件族需要 UiState + program_store（UI 线程独占）。PostMessage + 有界等结果。
        struct ProgReq { remote::Parsed p; Json result; HANDLE event; bool ok; };
        auto* req = new ProgReq{p, Json::object(), CreateEventW(nullptr, TRUE, FALSE, nullptr), false};
        if (const HWND hwnd = runtime::main_hwnd.load(std::memory_order_relaxed)) {
          PostMessageW(hwnd, kMsgRemoteCmd, reinterpret_cast<WPARAM>(req), 0);
          const int64_t deadline = now_ms() + 10000;  // 启停含 UAC / 30s 关闭等待，留足余量
          while (now_ms() < deadline) {
            const DWORD w = WaitForSingleObject(req->event, 50);
            if (w == WAIT_OBJECT_0) {
              out = std::move(req->result);
              const bool ok = req->ok;
              CloseHandle(req->event);
              delete req;
              return ok;
            }
          }
          out["reason"] = "ui_timeout";
          CloseHandle(req->event);
          delete req;
          return false;
        }
        out["reason"] = "ui_unavailable";
        CloseHandle(req->event);
        delete req;
        return false;
      }
      case remote::Action::SetThermalGuard:
      case remote::Action::KillProcess:
      case remote::Action::SetInputLock: {
        // 危险操作族：set_thermal_guard 要 UiState + 落盘；kill_process 走 metrics_host
        // 后台执行器；set_input_lock 原子量生效。三者都需 UI 线程上下文（UiState / 锁）。
        struct DangerReq { remote::Parsed p; Json result; HANDLE event; bool ok; };
        auto* req = new DangerReq{p, Json::object(), CreateEventW(nullptr, TRUE, FALSE, nullptr), false};
        if (const HWND hwnd = runtime::main_hwnd.load(std::memory_order_relaxed)) {
          PostMessageW(hwnd, kMsgRemoteCmd, reinterpret_cast<WPARAM>(req), 0);
          const int64_t deadline = now_ms() + 8000;
          while (now_ms() < deadline) {
            const DWORD w = WaitForSingleObject(req->event, 50);
            if (w == WAIT_OBJECT_0) {
              out = std::move(req->result);
              const bool ok = req->ok;
              CloseHandle(req->event);
              delete req;
              return ok;
            }
          }
          out["reason"] = "ui_timeout";
          CloseHandle(req->event);
          delete req;
          return false;
        }
        out["reason"] = "ui_unavailable";
        CloseHandle(req->event);
        delete req;
        return false;
      }
      default:
        out["reason"] = "unknown_command";
        return false;
    }
  };
  if (!remote::process_delivery(session, reply, id, expires, now_ms, save, exec)) {
    set_status("回执写入失败，请检查本机存储");
  }
}
}  // namespace

// 全量能力顺序（与数据库 check_caps 的 allowed 顺序一致；追加迁移往这里补）。
// 必须逐条与客户端真正能执行的命令对应：多声明的能力会让网页端下发必失败的命令。
const char* const kAllCaps[] = {
    "volume_set", "volume_step", "volume_mute",
    "monitor_off", "monitor_on", "set_brightness", "get_brightness", "diagnose_power",
    "hibernate", "sleep", "wake", "schedule_create", "schedule_cancel", "status_refresh",
    "set_wake_keep_awake",
    "program_start", "program_stop", "program_schedule_upsert", "program_schedule_delete",
    "program_config_upsert", "program_config_delete",
    "set_thermal_guard", "kill_process", "set_input_lock",
};

// 能力组 → 命令列表（设置页按组开关）。组与 kAllCaps 必须一一对应：有组的命令
// 一定在 kAllCaps 里，kAllCaps 里的命令也一定有归属的组（漏了组就等于该能力
// 永远无法从本机授权，网页端只能看到 capability unavailable）。
const char* const kGroupCommands[static_cast<size_t>(CapGroup::Count)][8] = {
    {"monitor_off", "monitor_on", "set_brightness", "get_brightness", "diagnose_power", nullptr},
    {"hibernate", "sleep", "wake", "schedule_create", "schedule_cancel", "status_refresh",
     "set_wake_keep_awake", nullptr},
    {"program_start", "program_stop", "program_schedule_upsert", "program_schedule_delete",
     "program_config_upsert", "program_config_delete", nullptr},
    {"set_thermal_guard", "kill_process", nullptr},
    {"set_input_lock", nullptr},
};

// 按固定顺序重建能力数组（增删后调用），保证与数据库顺序一致 —— PostgreSQL 数组
// 比较认顺序，顺序漂移会让每次轮询都重写能力并取消在途命令。
Json canonical_caps(const Json& caps) {
  Json out = Json::array();
  for (const char* name : kAllCaps) {
    if (std::find(caps.begin(), caps.end(), name) != caps.end()) out.push_back(name);
  }
  return out;
}

bool paired() {
  std::lock_guard<std::mutex> lock(state_mutex);
  initialize_locked();
  return !session.is_null();
}

bool capability_group_enabled(CapGroup group) {
  std::lock_guard<std::mutex> lock(state_mutex);
  initialize_locked();
  if (session.is_null()) return false;
  const Json caps = caps_of(session);
  for (int i = 0; kGroupCommands[static_cast<size_t>(group)][i] != nullptr; ++i) {
    if (std::find(caps.begin(), caps.end(), kGroupCommands[static_cast<size_t>(group)][i]) !=
        caps.end()) {
      return true;
    }
  }
  return false;
}

void set_capability_group(CapGroup group, bool enabled) {
  std::lock_guard<std::mutex> lock(state_mutex);
  initialize_locked();
  if (session.is_null()) {
    // 未配对时没有任何可上报的凭据：开关点了也只会静默落空，必须说清楚。
    set_status("请先完成远程配对，再开启远程能力");
    return;
  }
  Json caps = caps_of(session);
  for (int i = 0; kGroupCommands[static_cast<size_t>(group)][i] != nullptr; ++i) {
    const std::string cmd = kGroupCommands[static_cast<size_t>(group)][i];
    const auto it = std::find(caps.begin(), caps.end(), cmd);
    if (enabled && it == caps.end()) caps.push_back(cmd);
    if (!enabled && it != caps.end()) caps.erase(it);
  }
  session["caps"] = canonical_caps(caps);
  if (!save(session)) {
    set_status("授权保存失败，请检查本机存储");
    return;
  }
  // 立刻唤醒轮询线程，不等下一个 10~86400 秒的节拍：开关的可见效果是网页端能否
  // 立刻下发该组命令，等 50 秒（默认间隔）会让人以为开关没生效。
  caps_pending = true;
  set_status(enabled ? "远程能力已更新，正在同步到云端" : "远程能力已收窄，正在同步到云端");
  if (runtime::claim_event) SetEvent(runtime::claim_event);
}

std::string status_text() {
  std::lock_guard<std::mutex> lock(state_mutex);
  initialize_locked();
  return status;
}

void pair_from_clipboard(HWND owner) {
  auto token = clipboard_token(owner);
  if (token.empty()) {
    MessageBoxW(owner, L"请先复制网页生成的一次性配对码。", L"Dormouse 配对", MB_OK);
    return;
  }
  if (MessageBoxW(owner, L"允许生成此配对码的账号远程设置本机主音量（含步进与静音）吗？可随时在本机关闭。",
                  L"配对并允许音量控制", MB_YESNO | MB_DEFBUTTON2 | MB_ICONQUESTION) != IDYES) return;
  std::lock_guard<std::mutex> lock(state_mutex);
  initialize_locked();
  if (!session.is_null()) { set_status("请先关闭当前配对，再连接其他账号"); return; }
  ++generation;
  pending_pair = std::move(token);
  set_status("正在配对…");
  if (runtime::claim_event) SetEvent(runtime::claim_event);
}

void disable() {
  std::lock_guard<std::mutex> lock(state_mutex);
  initialized = true;
  ++generation;
  pending_pair.clear();
  session = nullptr;
  device_auth::set_cloud_state(device_auth::CloudState::Disabled);
  const bool removed = DeleteFileW(state_path().c_str()) != 0 || GetLastError() == ERROR_FILE_NOT_FOUND;
  set_status(removed || save(nullptr) ? "远程控制已关闭" : "本次已关闭，凭据删除失败，请在网页撤销此设备");
  if (runtime::claim_event) SetEvent(runtime::claim_event);
}

void cloud_worker(UiState& state) {
  while (runtime::running.load()) {
    try { cycle(); }
    catch (const std::exception&) {
      std::lock_guard<std::mutex> lock(state_mutex);
      set_status("设备响应无效，本轮已停止");
    }
    const int seconds = std::clamp(state.settings.cloud_poll_interval_sec.load(), 10, 86400);
    HANDLE handles[] = {runtime::stop_event, runtime::claim_event};
    if (!handles[0]) return;
    auto wait = WaitForMultipleObjects(handles[1] ? 2 : 1, handles, FALSE, seconds * 1000);
    if (wait == WAIT_OBJECT_0 || wait == WAIT_FAILED) return;
  }
}
}  // namespace gui::cloud_link
