// WinHTTP 实现。
#include "http_client.h"

#include <string>
#include <vector>

#include <windows.h>
#include <winhttp.h>

#include "nlohmann/json.hpp"
#include "version.h"

#ifdef _MSC_VER
#pragma comment(lib, "winhttp.lib")
#endif

namespace http_client {
bool is_success_http_status(unsigned long status_code) {
  return status_code >= 200 && status_code < 300;
}

std::string rpc_base_url(const std::string& endpoint_url) {
  if (endpoint_url.empty()) {
    return "";
  }

  std::string base = endpoint_url;
  while (!base.empty() && base.back() == '/') {
    base.pop_back();
  }

  constexpr const char* kRpcPath = "/rest/v1/rpc";
  constexpr size_t kRpcPathLength = 12;
  if (base.size() < kRpcPathLength ||
      base.compare(base.size() - kRpcPathLength, kRpcPathLength, kRpcPath) != 0) {
    base += kRpcPath;
  }
  return base + "/";
}

namespace {

constexpr DWORD kTimeoutMs = 5000;

// 编译期端点。为空 → 纯离线。
std::string endpoint_url() {
  const char* url = HIBERNATE_CTL_SUPABASE_URL;
  if (url == nullptr || url[0] == '\0') {
    return "";
  }
  return url;
}

std::string endpoint_key() {
  const char* key = HIBERNATE_CTL_SUPABASE_KEY;
  if (key == nullptr || key[0] == '\0') {
    return "";
  }
  return key;
}

// 从 "https://host[:port]/path..." 解析出 host/port/path。
struct Endpoint {
  std::wstring host;
  INTERNET_PORT port = 443;
  std::wstring path;  // 含前导 /，如 /rest/v1/rpc/xxx
  bool secure = true;  // scheme 为 https（或未写 scheme）时为 true
};

bool parse_endpoint(const std::string& url, Endpoint& out) {
  std::string rest = url;
  std::string scheme;
  size_t scheme_pos = rest.find("://");
  if (scheme_pos != std::string::npos) {
    scheme = rest.substr(0, scheme_pos);
    rest = rest.substr(scheme_pos + 3);
  }
  bool secure = scheme.empty() || scheme == "https";

  size_t slash = rest.find('/');
  std::string host_port = slash == std::string::npos ? rest : rest.substr(0, slash);
  std::string path = slash == std::string::npos ? "/" : rest.substr(slash);
  if (path.empty()) {
    path = "/";
  }

  std::string host = host_port;
  INTERNET_PORT port = secure ? 443 : 80;
  size_t colon = host_port.rfind(':');
  if (colon != std::string::npos) {
    host = host_port.substr(0, colon);
    try {
      port = static_cast<INTERNET_PORT>(std::stoi(host_port.substr(colon + 1)));
    } catch (...) {
      port = secure ? 443 : 80;
    }
  }
  if (host.empty()) {
    return false;
  }

  auto to_wide = [](const std::string& s) {
    int size = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring w(static_cast<size_t>(size) - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &w[0], size);
    return w;
  };
  out.host = to_wide(host);
  out.port = port;
  out.path = to_wide(path);
  out.secure = secure;
  return true;
}

class WinHttpSession {
 public:
  explicit WinHttpSession(const Endpoint& ep) : ep_(ep) {
    session_ = WinHttpOpen(L"hibernate-ctl/" HIBERNATE_CTL_VERSION,
                           WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                           WINHTTP_NO_PROXY_BYPASS, 0);
    if (session_ == nullptr) {
      throw std::runtime_error("WinHttpOpen 失败");
    }
    // 连接/发送/接收全链路 5s 内放弃
    WinHttpSetTimeouts(session_, kTimeoutMs, kTimeoutMs, kTimeoutMs, kTimeoutMs);
    connect_ = WinHttpConnect(session_, ep_.host.c_str(), ep_.port, 0);
    if (connect_ == nullptr) {
      throw std::runtime_error("WinHttpConnect 失败");
    }
  }
  ~WinHttpSession() {
    if (request_) {
      WinHttpCloseHandle(request_);
    }
    if (connect_) {
      WinHttpCloseHandle(connect_);
    }
    if (session_) {
      WinHttpCloseHandle(session_);
    }
  }

  // WinHTTP 匿名 RPC 请求：apikey + Bearer + Prefer header，POST JSON body。
  bool post_rpc(const std::string& rpc_path, const std::string& json_body,
                const std::string& key, unsigned long& out_status,
                std::string& out_body) {
    // 拼接 /rest/v1/rpc/<fn>。避免 ep_.path 为空或已含尾斜杠时产生双斜杠（PostgREST 会 404）。
    std::wstring path = ep_.path;
    if (!path.empty() && path.back() == L'/') {
      path += to_wide(rpc_path);
    } else {
      path += L"/" + to_wide(rpc_path);
    }
    // https 端点必须带 WINHTTP_FLAG_SECURE，否则对 443 端口发明文 HTTP，
    // Cloudflare 会返回 400 "The plain HTTP request was sent to HTTPS port"。
    DWORD request_flags = ep_.secure ? WINHTTP_FLAG_SECURE : 0;
    request_ = WinHttpOpenRequest(connect_, L"POST", path.c_str(), nullptr,
                                  WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                  request_flags);
    if (request_ == nullptr) {
      return false;
    }
    DWORD redirect_policy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    if (!WinHttpSetOption(request_, WINHTTP_OPTION_REDIRECT_POLICY, &redirect_policy,
                          sizeof(redirect_policy))) return false;
    std::string headers = "Content-Type: application/json\r\n";
    if (!key.empty()) {
      headers += "apikey: " + key + "\r\n";
      if (key.rfind("sb_publishable_", 0) != 0) headers += "Authorization: Bearer " + key + "\r\n";
    }
    headers += "Prefer: return=representation\r\n";
    std::wstring wheaders;
    {
      int size = MultiByteToWideChar(CP_UTF8, 0, headers.c_str(), -1, nullptr, 0);
      wheaders.resize(static_cast<size_t>(size) - 1);
      MultiByteToWideChar(CP_UTF8, 0, headers.c_str(), -1, &wheaders[0], size);
    }
    if (!WinHttpSendRequest(request_, wheaders.c_str(), static_cast<DWORD>(wheaders.size()),
                            WINHTTP_NO_REQUEST_DATA, 0, static_cast<DWORD>(json_body.size()), 0)) {
      return false;
    }
    if (!json_body.empty()) {
      DWORD written = 0;
      if (!WinHttpWriteData(request_, json_body.data(), static_cast<DWORD>(json_body.size()),
                            &written) || written != json_body.size()) {
        return false;
      }
    }
    if (!WinHttpReceiveResponse(request_, nullptr)) {
      return false;
    }
    DWORD status = 0;
    DWORD status_size = sizeof(status);
    if (!WinHttpQueryHeaders(request_, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_size,
                             WINHTTP_NO_HEADER_INDEX)) {
      return false;
    }
    out_status = status;
    out_body.clear();
    DWORD avail = 0;
    do {
      if (!WinHttpQueryDataAvailable(request_, &avail)) return false;
      if (avail == 0) break;
      if (avail > 1024 * 1024 - out_body.size()) return false;
      std::vector<char> buf(avail);
      DWORD read = 0;
      if (!WinHttpReadData(request_, buf.data(), avail, &read) || read == 0) return false;
      out_body.append(buf.data(), read);
    } while (true);
    return true;
  }

 private:
  static std::wstring to_wide(const std::string& s) {
    int size = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring w(static_cast<size_t>(size) - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &w[0], size);
    return w;
  }

  Endpoint ep_;
  HINTERNET session_ = nullptr;
  HINTERNET connect_ = nullptr;
  HINTERNET request_ = nullptr;
};

}  // namespace

// ---- 设备认证码模型（DC-）----

namespace {

// 通用 RPC POST，返回响应体（失败/空返回 false）。
bool post_rpc_json(const std::string& rpc, const nlohmann::json& body,
                   std::string& out_body, std::string* out_error = nullptr) {
  std::string url = rpc_base_url(endpoint_url());
  std::string key = endpoint_key();
  if (url.empty() || key.empty()) {
    if (out_error != nullptr) *out_error = "cloud endpoint is not configured";
    return false;
  }
  Endpoint ep;
  if (!parse_endpoint(url, ep)) {
    if (out_error != nullptr) *out_error = "invalid cloud endpoint";
    return false;
  }
  try {
    WinHttpSession session(ep);
    unsigned long status = 0;
    if (!session.post_rpc(rpc, body.dump(), key, status, out_body)) {
      if (out_error != nullptr) *out_error = "network request failed";
      return false;
    }
    if (!is_success_http_status(status)) {
      if (out_error != nullptr) {
        *out_error = "HTTP " + std::to_string(status);
        if (!out_body.empty()) *out_error += ": " + out_body;
      }
      return false;
    }
    return true;
  } catch (const std::exception& error) {
    if (out_error != nullptr) *out_error = error.what();
    return false;
  }
}

void post_rpc_silent(const std::string& rpc, const nlohmann::json& body) {
  std::string out;
  post_rpc_json(rpc, body, out);
}

}  // namespace

bool device_rpc(const std::string& name, const nlohmann::json& body, nlohmann::json& response) {
  if (endpoint_url().rfind("https://", 0) != 0) return false;
  std::string text;
  if (!post_rpc_json(name, body, text)) return false;
  response = text.empty() ? nlohmann::json(nullptr) : nlohmann::json::parse(text, nullptr, false);
  return !response.is_discarded();
}

DeviceCloudStatus register_device(const std::string& normalized_code,
                                  const std::string& machine_id_hash,
                                  const std::string& machine_id_digest,
                                  const std::string& device_name,
                                  const std::string& version) {
  DeviceCloudStatus st;
  nlohmann::json body;
  body["p_code"] = normalized_code;
  body["p_machine_id_hash"] = machine_id_hash;
  body["p_machine_id_digest"] = machine_id_digest;
  body["p_device_name"] = device_name;
  body["p_version"] = version;
  std::string out;
  if (!post_rpc_json("register_device", body, out, &st.error)) {
    return st;
  }
  if (out.empty()) {
    st.ok = true;
    return st;
  }
  try {
    nlohmann::json resp = nlohmann::json::parse(out);
    if (resp.is_object() && resp.contains("status")) {
      st.status = resp.at("status").get<std::string>();
      st.ok = true;
    }
  } catch (const std::exception& error) {
    st.error = error.what();
  }
  return st;
}

void report_device_status(const std::string& normalized_code,
                          const std::string& machine_id_hash,
                          const nlohmann::json& status_snapshot,
                          const std::string& version) {
  nlohmann::json body;
  body["p_code"] = normalized_code;
  body["p_machine_id_hash"] = machine_id_hash;
  body["p_status"] = status_snapshot;
  body["p_version"] = version;
  post_rpc_silent("report_device_status", body);
}

void report_device_metrics(const std::string& normalized_code,
                           const std::string& machine_id_hash,
                           const nlohmann::json& samples) {
  if (!samples.is_array() || samples.empty()) return;
  // 与服务端上限对齐（300 条 = 5 分钟）。超了会被整批拒绝，
  // 因此在这里先截断而不是把错误留给服务端 —— 那样会连好数据一起丢。
  if (samples.size() > 300) {
    nlohmann::json trimmed = nlohmann::json::array();
    for (size_t i = 0; i < 300; ++i) trimmed.push_back(samples[i]);
    nlohmann::json body;
    body["p_code"] = normalized_code;
    body["p_machine_id_hash"] = machine_id_hash;
    body["p_samples"] = trimmed;
    post_rpc_silent("report_device_metrics", body);
    return;
  }
  nlohmann::json body;
  body["p_code"] = normalized_code;
  body["p_machine_id_hash"] = machine_id_hash;
  body["p_samples"] = samples;
  post_rpc_silent("report_device_metrics", body);
}

std::vector<RemoteCommand> pull_device_commands(const std::string& normalized_code,
                                                const std::string& machine_id_hash) {
  std::vector<RemoteCommand> cmds;
  nlohmann::json body;
  body["p_code"] = normalized_code;
  body["p_machine_id_hash"] = machine_id_hash;
  std::string out;
  if (!post_rpc_json("pull_device_commands", body, out)) {
    return cmds;
  }
  try {
    nlohmann::json resp = nlohmann::json::parse(out);
    if (resp.is_array()) {
      for (const auto& item : resp) {
        RemoteCommand cmd;
        cmd.id = item.value("id", "");
        cmd.command = item.value("command", "");
        if (item.contains("payload")) {
          cmd.payload = item["payload"];
        } else {
          cmd.payload = nlohmann::json::object();
        }
        if (!cmd.id.empty() && !cmd.command.empty()) {
          cmds.push_back(std::move(cmd));
        }
      }
    }
  } catch (const std::exception&) {
  }
  return cmds;
}

void ack_device_command(const std::string& normalized_code,
                        const std::string& machine_id_hash,
                        const std::string& command_id,
                        const nlohmann::json& result) {
  nlohmann::json body;
  body["p_code"] = normalized_code;
  body["p_machine_id_hash"] = machine_id_hash;
  body["p_command_id"] = command_id;
  body["p_result"] = result;
  post_rpc_silent("ack_device_command", body);
}

// ---- 升级推送 ----

bool get_latest_release(std::string& out_body, std::string& out_error) {
  nlohmann::json body;
  body["channel"] = "cpp";
  return post_rpc_json("get_latest_release", body, out_body, &out_error);
}

namespace {

// RAII 关闭 WinHTTP 句柄组（session/connect/request 逐级关闭）。
struct ScopedWinHttp {
  ~ScopedWinHttp() {
    if (request != nullptr) WinHttpCloseHandle(request);
    if (connect != nullptr) WinHttpCloseHandle(connect);
    if (session != nullptr) WinHttpCloseHandle(session);
  }
  HINTERNET session = nullptr;
  HINTERNET connect = nullptr;
  HINTERNET request = nullptr;
};

}  // namespace

bool https_download(const std::string& url, const std::wstring& dest_path,
                    uint64_t max_bytes,
                    const std::function<void(uint64_t, uint64_t)>& progress,
                    const std::function<bool()>& cancel, std::string& out_error) {
  if (url.rfind("https://", 0) != 0) {
    out_error = "download url must be https";
    return false;
  }
  Endpoint ep;
  if (!parse_endpoint(url, ep) || !ep.secure) {
    out_error = "invalid download url";
    return false;
  }

  HANDLE file = CreateFileW(dest_path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    out_error = "cannot write destination (directory not writable?)";
    return false;
  }

  const auto fail = [&](const std::string& why) {
    CloseHandle(file);
    DeleteFileW(dest_path.c_str());  // 失败时清掉半截文件
    out_error = why;
    return false;
  };

  ScopedWinHttp h;
  h.session = WinHttpOpen(L"hibernate-ctl/" HIBERNATE_CTL_VERSION,
                          WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                          WINHTTP_NO_PROXY_BYPASS, 0);
  // 下载大对象：连接/发送沿用 5s；收包放宽到 15s（慢镜像不误杀）。取消检查在
  // 数据块之间进行，因此停止工作线程的 join 至多等一个收包超时。
  if (h.session != nullptr) {
    WinHttpSetTimeouts(h.session, 5000, 5000, 15000, 15000);
  }
  if (h.session == nullptr) return fail("network session failed");
  h.connect = WinHttpConnect(h.session, ep.host.c_str(), ep.port, 0);
  if (h.connect == nullptr) return fail("network connection failed");
  h.request = WinHttpOpenRequest(h.connect, L"GET", ep.path.c_str(), nullptr,
                                 WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                 WINHTTP_FLAG_SECURE);
  if (h.request == nullptr ||
      !WinHttpSendRequest(h.request, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                          WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
      !WinHttpReceiveResponse(h.request, nullptr)) {
    return fail("network request failed");
  }

  DWORD status = 0;
  DWORD status_size = sizeof(status);
  if (!WinHttpQueryHeaders(h.request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                           WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_size,
                           WINHTTP_NO_HEADER_INDEX) ||
      !is_success_http_status(status)) {
    return fail("HTTP " + std::to_string(status));
  }

  // Content-Length 可选（分块传输拿不到 → total=0，进度条退化为不确定态）。
  uint64_t total = 0;
  {
    DWORD len = 0;
    DWORD len_size = sizeof(len);
    if (WinHttpQueryHeaders(h.request,
                            WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &len, &len_size,
                            WINHTTP_NO_HEADER_INDEX)) {
      total = len;
    }
  }
  if (total != 0 && total > max_bytes) {
    return fail("download too large");
  }

  uint64_t done = 0;
  bool query_failed = false;
  while (true) {
    if (cancel != nullptr && cancel()) return fail("cancelled");
    DWORD avail = 0;
    if (!WinHttpQueryDataAvailable(h.request, &avail)) {
      // 查询失败 ≠ 正常结束（正常结束返回 TRUE 且 avail==0）。记下来，等循环外
      // 结合 Content-Length 判定：收满了才算完整。
      query_failed = true;
      break;
    }
    if (avail == 0) break;
    if (done + avail > max_bytes) return fail("download exceeds size limit");
    std::vector<char> buf(avail);
    DWORD read = 0;
    if (!WinHttpReadData(h.request, buf.data(), avail, &read)) {
      return fail("network read failed");
    }
    if (read == 0) break;
    DWORD written = 0;
    // WriteFile 第 5 参是 OVERLAPPED*：同步写必须显式给 nullptr（没有默认实参）。
    if (!WriteFile(file, buf.data(), read, &written, nullptr) || written != read) {
      return fail("disk write failed");
    }
    done += read;
    if (progress != nullptr) progress(done, total);
  }

  // 传输完整性：服务器给了 Content-Length 就必须收满。
  // 此前只由 updater 按发布记录的 file_size 兜底，而 file_size 允许为 0（未知）——
  // 那种情况下连接中途断开会把半截 exe 当成下载成功，自替换后直接把安装弄坏。
  if (total != 0 && done != total) {
    return fail("download incomplete: " + std::to_string(done) + " of " +
                std::to_string(total) + " bytes");
  }
  // 没有 Content-Length（分块传输）时只能靠「查询失败」这个信号判断收包异常。
  if (query_failed && total == 0) {
    return fail("network read failed");
  }
  CloseHandle(file);
  return true;
}

}  // namespace http_client
