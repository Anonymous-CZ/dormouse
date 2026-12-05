// DC 设备认证云端客户端。
// 端点地址由编译期宏 DORMOUSE_SUPABASE_URL / DORMOUSE_SUPABASE_KEY 提供，
// 为空字符串时本模块直接返回 OFFLINE（纯离线构建）。
#pragma once

#include <functional>
#include <string>

#include "nlohmann/json.hpp"

namespace http_client {

// ---- 设备认证码模型（DC-）----

// Supabase RPC 的成功语义由 HTTP 状态码决定；204 可以是合法的空成功响应。
bool is_success_http_status(unsigned long status_code);

// 将 Supabase 项目 URL 或已有 RPC 基址规范化为可直接追加函数名的 RPC 基址。
std::string rpc_base_url(const std::string& endpoint_url);

// 返回已解析的成功响应；设备凭据仅通过 HTTPS 传输。
// out_error 非空时写入失败原因（"HTTP 400: {"code":"22023","message":"invalid
// capabilities"}" 这类摘要）—— 云端会整条拒绝请求（例如能力列表里有一条不在
// check_caps 白名单），调用方需要把原因显示给用户，否则表现为「点了没反应」。
bool device_rpc(const std::string& name, const nlohmann::json& body, nlohmann::json& response,
                std::string* out_error = nullptr);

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

// 取 GitHub Releases 的最新发布记录（GET /repos/{repo}/releases/latest）。
// out_body 为原始 JSON 文本。
//
// ETag 条件请求：inout_etag 非空时带 If-None-Match；服务器回 304 时返回 true 且
// out_not_modified 置真、out_body 留空 —— **304 不消耗匿名配额**（实测），因此
// 24h 一次的自动检查在版本没变时近乎零成本。拿到新 ETag 时写回 inout_etag。
// 仓库地址非法 / 网络失败 / 非 2xx（且非 304）返回 false（out_error 携带摘要）。
bool github_latest_release(const std::string& repo, std::string& inout_etag,
                           bool& out_not_modified, std::string& out_body,
                           std::string& out_error);

// 通用 HTTPS 流式下载（升级包）。url 必须是 https 绝对地址；dest 为 UTF-16 目标
// 路径（已存在则覆盖）。max_bytes 为防御性体积上限；progress(done, total) 在
// 数据块之间回调（total=0 表示服务器未给出 Content-Length）；cancel 返回 true
// 时中止（out_error 置为 "cancelled"）。重定向仅允许 https→https（WinHTTP 默认策略）。
bool https_download(const std::string& url, const std::wstring& dest_path,
                    uint64_t max_bytes,
                    const std::function<void(uint64_t, uint64_t)>& progress,
                    const std::function<bool()>& cancel, std::string& out_error);

}  // namespace http_client
