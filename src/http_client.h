// DC 设备认证云端客户端。
// 端点地址由编译期宏 HIBERNATE_CTL_SUPABASE_URL / HIBERNATE_CTL_SUPABASE_KEY 提供，
// 为空字符串时本模块直接返回 OFFLINE（纯离线构建）。
#pragma once

#include <functional>
#include <string>
#include <vector>

#include "nlohmann/json.hpp"

namespace http_client {

// ---- 设备认证码模型（DC-）----

// 云端返回的设备状态。
struct DeviceCloudStatus {
  bool ok = false;            // RPC 是否成功
  std::string status;         // pending | claimed | disabled | not_found
  std::string error;          // 网络或 Supabase RPC 错误摘要
};

// Supabase RPC 的成功语义由 HTTP 状态码决定；204 可以是合法的空成功响应。
bool is_success_http_status(unsigned long status_code);

// 将 Supabase 项目 URL 或已有 RPC 基址规范化为可直接追加函数名的 RPC 基址。
std::string rpc_base_url(const std::string& endpoint_url);

// 远程指令（由云端拉取）。
struct RemoteCommand {
  std::string id;
  std::string command;        // hibernate|sleep|wake|schedule_create|schedule_cancel|status_refresh
                              // |volume_*|monitor_*|set_brightness|get_brightness|diagnose_power
                              // |set_wake_keep_awake|set_input_lock
                              //（完整集合见 cloud_link.cpp 的 exec_remote_command）
  nlohmann::json payload;     // 指令参数（复用 REST body 格式）
};

// 注册/刷新设备（幂等：不存在注册 pending；同机刷心跳；异机 bound_other）。
DeviceCloudStatus register_device(const std::string& normalized_code,
                                  const std::string& machine_id_hash,
                                  const std::string& machine_id_digest,
                                  const std::string& device_name,
                                  const std::string& version);

// 心跳 + 状态快照上报。失败静默。
void report_device_status(const std::string& normalized_code,
                          const std::string& machine_id_hash,
                          const nlohmann::json& status_snapshot,
                          const std::string& version);

// 性能采样批量上报（HC 3.20.0）。p_samples 是一次调用带的多条一分钟聚合，
// 上限 300 条（5 分钟）—— 超出会被服务端整批拒绝，因此调用方必须先截断。
// 与 report_device_status 同一套匿名身份（设备码 + 机器指纹），失败静默。
void report_device_metrics(const std::string& normalized_code,
                           const std::string& machine_id_hash,
                           const nlohmann::json& samples);

// 拉取待执行指令（同时标记 delivered）。失败返回空。
std::vector<RemoteCommand> pull_device_commands(const std::string& normalized_code,
                                                const std::string& machine_id_hash);

// 回执指令执行结果。失败静默。
void ack_device_command(const std::string& normalized_code,
                        const std::string& machine_id_hash,
                        const std::string& command_id,
                        const nlohmann::json& result);

// 返回已解析的成功响应；设备凭据仅通过 HTTPS 传输。
bool device_rpc(const std::string& name, const nlohmann::json& body, nlohmann::json& response);

// 执行前持久化 unknown。进程中断后，同一命令仅补发回执。
using Json = nlohmann::json;
inline bool confirms_receipt(const Json& reply, const std::string& id) {
  if (!reply.is_object() || !reply.contains("command_id") || reply.at("command_id") != id ||
      !reply.contains("status")) return false;
  const auto& result = reply.at("status");
  return result == "succeeded" || result == "failed" || result == "unknown" ||
         result == "expired" || result == "cancelled";
}

inline bool process_volume_delivery(Json& session, const Json& command, const std::string& id,
                                    int64_t expires, const std::function<int64_t()>& now,
                                    const std::function<bool(const Json&)>& save,
                                    const std::function<bool(int)>& set_volume) {
  if (!command.is_object()) return false;
  auto next = session;
  auto& receipts = next.at("receipts");
  auto commit = [&]() {
    if (!save(next)) return false;
    session = next;
    return true;
  };
  if (receipts.contains(id)) {
    receipts[id]["sent"] = false;
    return commit();
  }
  const auto received = now();
  for (auto it = receipts.begin(); it != receipts.end();) {
    if (it.value().at("sent") == true && it.value().at("expires") <= received) it = receipts.erase(it);
    else ++it;
  }
  if (receipts.size() >= 4096) return false;
  auto& receipt = receipts[id];
  receipt = {{"status", "failed"}, {"sent", false}, {"expires", expires}};
  if (expires <= received) { receipt["status"] = "expired"; return commit(); }
  if (!command.contains("command") || command.at("command") != "volume_set" ||
      !command.contains("payload")) return commit();
  const auto& args = command.at("payload");
  if (!args.is_object() || args.size() != 1 || !args.contains("level")) return commit();
  const auto& level = args.at("level");
  if (!level.is_number_integer() || level < 0 || level > 100) return commit();
  receipt["status"] = "unknown";
  if (!commit()) return false;
  if (expires <= now()) receipt["status"] = "expired";
  else receipt["status"] = set_volume(level.get<int>()) ? "succeeded" : "failed";
  return commit();
}

// ---- 升级推送（updater 模块使用）----

// 调用匿名 RPC get_latest_release('cpp')，out_body 为原始 JSON 文本。
// 端点未配置 / 网络失败返回 false（out_error 携带摘要）。
bool get_latest_release(std::string& out_body, std::string& out_error);

// 通用 HTTPS 流式下载（升级包）。url 必须是 https 绝对地址；dest 为 UTF-16 目标
// 路径（已存在则覆盖）。max_bytes 为防御性体积上限；progress(done, total) 在
// 数据块之间回调（total=0 表示服务器未给出 Content-Length）；cancel 返回 true
// 时中止（out_error 置为 "cancelled"）。重定向仅允许 https→https（WinHTTP 默认策略）。
bool https_download(const std::string& url, const std::wstring& dest_path,
                    uint64_t max_bytes,
                    const std::function<void(uint64_t, uint64_t)>& progress,
                    const std::function<bool()>& cancel, std::string& out_error);

}  // namespace http_client
