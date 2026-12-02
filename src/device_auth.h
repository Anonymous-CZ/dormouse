// 设备认证：客户端生成唯一设备认证码（DC-XXXX-XXXX-XXXX-XXXX），
// 网页端登录后填入认领即可远程控制本机（一账号最多 3 台）。
// 落盘 device.json（code / machineIdHash / deviceName / createdAtMs）。
// 取代已退役的 HC-XXXX 授权码体系。
#pragma once

#include <cstdint>
#include <cctype>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>

namespace device_auth {

// 设备在云端的绑定状态。
enum class CloudState {
  Unknown,    // 尚未联网注册或查询失败
  Pending,    // 已注册、等待用户在网页端认领
  Claimed,    // 已被某账号认领（可接收远程指令）
  Disabled,   // 被解绑/禁用（可重新注册）
};

struct DeviceIdentity {
  std::string code;             // 规范化认证码（DC + 16 字符，无连字符）
  std::string machine_id_hash;  // 64 hex
  std::string machine_id_digest;  // 前 8 hex
  std::string device_name;      // 计算机名
  int64_t created_at_ms = 0;
};

inline constexpr char DEVICE_CODE_ALPHABET[] = "0123456789ABCDEFGHJKLMNPQRTUWXY";

inline std::string normalize_code(const std::string& raw) {
  std::string normalized;
  normalized.reserve(raw.size());
  for (unsigned char ch : raw) {
    if (ch == '-' || std::isspace(ch)) continue;
    normalized.push_back(static_cast<char>(std::toupper(ch)));
  }
  return normalized;
}

inline bool is_valid_code(const std::string& normalized) {
  if (normalized.size() != 18 || normalized.compare(0, 2, "DC") != 0) return false;
  for (size_t index = 2; index < normalized.size(); ++index) {
    if (std::strchr(DEVICE_CODE_ALPHABET, normalized[index]) == nullptr) return false;
  }
  return true;
}

// 初始化：读取/生成设备身份。首次调用时若 device.json 不存在则生成新码。
// 返回 false 表示持久化失败（仍可用内存态身份）。
bool ensure_identity();

// 当前设备身份（须先 ensure_identity）。线程安全。
DeviceIdentity identity();

// 规范化认证码（带连字符展示格式 DC-XXXX-XXXX-XXXX-XXXX）。
std::string display_code(const std::string& normalized);

// 云端状态更新（由 http_client 轮询线程写回）。线程安全。
void set_cloud_state(CloudState s);
CloudState cloud_state();
const char* cloud_state_str(CloudState s);

// register_device RPC 的 status 字段 → CloudState 的纯映射（header-only，便于单测）。
//
// 需要知道的云端语义（见 supabase/migrations/202609020004_retire_hc_licenses.sql）：
//  - 实际只会返回 pending / claimed / bound_other（新码直接登记为 pending）；
//  - 已 disabled 的设备再次注册会被重置回 pending，故 "disabled" 只是兜底分支；
//  - bound_other = 同一个码被另一台机器占用（云端可能顺带把该行置为 disabled），
//    本机在这种情况下不可用，需要重置设备码后重新认领；
//  - 未知/空字符串一律归为 Unknown，绝不臆测为已认领。
inline CloudState cloud_state_from_status(const std::string& status) {
  if (status == "claimed") return CloudState::Claimed;
  if (status == "pending") return CloudState::Pending;
  if (status == "bound_other" || status == "disabled") return CloudState::Disabled;
  return CloudState::Unknown;
}

// 清除本地身份（生成本地新码；用于「重置设备码」）。
bool reset_identity();

}  // namespace device_auth
