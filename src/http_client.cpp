// WinHTTP 实现。
#include "http_client.h"

#include <cctype>
#include <chrono>
#include <ctime>
#include <string>
#include <thread>
#include <vector>

#include <windows.h>
#include <winhttp.h>

#include "download_retry.h"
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
  const char* url = DORMOUSE_SUPABASE_URL;
  if (url == nullptr || url[0] == '\0') {
    return "";
  }
  return url;
}

std::string endpoint_key() {
  const char* key = DORMOUSE_SUPABASE_KEY;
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
    session_ = WinHttpOpen(L"dormouse/" DORMOUSE_VERSION,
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

  // GitHub REST GET：带 Accept 与可选 If-None-Match，回读 ETag 响应头。
  // 重定向沿用 WinHTTP 默认策略（默认禁止 https→http 降级），不额外放宽。
  // out_rate_remaining / out_rate_reset（可空）：回读 X-RateLimit-Remaining /
  // X-RateLimit-Reset（epoch 秒），供调用方把 403 限流翻译成「约 N 分钟后再试」。
  bool get_json(const std::string& etag, unsigned long& out_status, std::string& out_body,
                std::string& out_etag, long long* out_rate_remaining = nullptr,
                long long* out_rate_reset = nullptr) {
    DWORD request_flags = ep_.secure ? WINHTTP_FLAG_SECURE : 0;
    request_ = WinHttpOpenRequest(connect_, L"GET", ep_.path.c_str(), nullptr,
                                  WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                  request_flags);
    if (request_ == nullptr) {
      return false;
    }
    std::string headers = "Accept: application/vnd.github+json\r\n";
    if (!etag.empty()) headers += "If-None-Match: " + etag + "\r\n";
    std::wstring wheaders;
    {
      int size = MultiByteToWideChar(CP_UTF8, 0, headers.c_str(), -1, nullptr, 0);
      wheaders.resize(static_cast<size_t>(size) - 1);
      MultiByteToWideChar(CP_UTF8, 0, headers.c_str(), -1, &wheaders[0], size);
    }
    if (!WinHttpSendRequest(request_, wheaders.c_str(), static_cast<DWORD>(wheaders.size()),
                            WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) {
      return false;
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

    // ETag 响应头（含引号原样保留，回送 If-None-Match 时必须连引号一起带）。
    out_etag.clear();
    DWORD etag_len = 0;
    if (WinHttpQueryHeaders(request_, WINHTTP_QUERY_ETAG, WINHTTP_HEADER_NAME_BY_INDEX, nullptr,
                            &etag_len, WINHTTP_NO_HEADER_INDEX) &&
        etag_len > 0) {
      std::wstring buf(etag_len / sizeof(wchar_t) + 1, L'\0');
      DWORD got = static_cast<DWORD>(buf.size() * sizeof(wchar_t));
      if (WinHttpQueryHeaders(request_, WINHTTP_QUERY_ETAG, WINHTTP_HEADER_NAME_BY_INDEX,
                              &buf[0], &got, WINHTTP_NO_HEADER_INDEX)) {
        buf.resize(got / sizeof(wchar_t));
        while (!buf.empty() && buf.back() == L'\0') buf.pop_back();
        out_etag = to_narrow(buf);
      }
    }

    // 限流相关响应头（X-RateLimit-*）：只在调用方要的时候回读。这些是数字串，
    // 64 个 wchar 足够；头不存在时 WinHttpQueryHeaders 返回 FALSE，直接给 -1。
    auto read_header_ll = [&](const wchar_t* name) -> long long {
      wchar_t buf[64] = {0};
      DWORD len = static_cast<DWORD>(sizeof(buf));
      if (!WinHttpQueryHeaders(request_, WINHTTP_QUERY_CUSTOM, name, buf, &len,
                               WINHTTP_NO_HEADER_INDEX)) {
        return -1;
      }
      long long value = 0;
      bool any = false;
      for (const wchar_t* p = buf; *p != L'\0'; ++p) {
        if (*p >= L'0' && *p <= L'9') {
          value = value * 10 + (*p - L'0');
          any = true;
        } else if (any) {
          break;  // 数字段已读完（后面是空白/单位）
        }
      }
      return any ? value : -1;
    };
    if (out_rate_remaining != nullptr) *out_rate_remaining = read_header_ll(L"X-RateLimit-Remaining");
    if (out_rate_reset != nullptr) *out_rate_reset = read_header_ll(L"X-RateLimit-Reset");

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

  static std::string to_narrow(const std::wstring& s) {
    if (s.empty()) return std::string();
    int size = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (size <= 1) return std::string();
    std::string out(static_cast<size_t>(size) - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.c_str(), -1, &out[0], size, nullptr, nullptr);
    return out;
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

bool device_rpc(const std::string& name, const nlohmann::json& body, nlohmann::json& response,
                std::string* out_error) {
  if (endpoint_url().rfind("https://", 0) != 0) {
    if (out_error != nullptr) *out_error = "cloud endpoint is not https";
    return false;
  }
  std::string text;
  if (!post_rpc_json(name, body, text, out_error)) return false;
  response = text.empty() ? nlohmann::json(nullptr) : nlohmann::json::parse(text, nullptr, false);
  if (response.is_discarded()) {
    if (out_error != nullptr) *out_error = "invalid response body";
    return false;
  }
  return true;
}

// ---- 升级推送 ----

namespace {
// 把 GitHub 的限流响应（403/429 + X-RateLimit-Remaining: 0 或 body 里含 rate limit）
// 翻译成给人看的中文提示；不是限流则返回空串。匿名配额 60 次/小时/IP，撞上时把
// 「约 N 分钟后再试」写清楚，比把 GitHub 的原始 JSON 直接甩到界面上强得多。
std::string rate_limit_message(unsigned long status, long long remaining, long long reset_epoch,
                               const std::string& body) {
  if (status != 403 && status != 429) return std::string();
  bool limited = remaining == 0;
  if (!limited) {
    std::string lower = body;
    for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    limited = lower.find("rate limit") != std::string::npos;
  }
  if (!limited) return std::string();
  if (reset_epoch > 0) {
    const long long now = static_cast<long long>(std::time(nullptr));
    const long long secs = reset_epoch - now;
    if (secs > 0) {
      const long long mins = (secs + 59) / 60;  // 向上取整到分钟
      return "GitHub 接口触发限流（匿名每小时 60 次），请约 " + std::to_string(mins) +
             " 分钟后再试";
    }
  }
  return "GitHub 接口触发限流（匿名每小时 60 次），请稍后再试";
}
}  // namespace

bool github_latest_release(const std::string& repo, const std::string& if_none_match,
                           bool& out_not_modified, std::string& out_body,
                           std::string& out_new_etag, std::string& out_error) {
  out_not_modified = false;
  out_body.clear();
  out_new_etag.clear();
  if (repo.empty() || repo.find('/') == std::string::npos) {
    out_error = "update repo is not configured";
    return false;
  }
  // 固定走 api.github.com 的 REST 端点。刻意不拼接任何用户可控的前缀：repo 只出现在
  // 路径中段，且必须是 owner/name 两段 —— 少一段说明配置写错了，直接失败而不是
  // 打到一个意外的地址上去。
  Endpoint ep;
  if (!parse_endpoint("https://api.github.com/repos/" + repo + "/releases/latest", ep) ||
      !ep.secure) {
    out_error = "invalid update endpoint";
    return false;
  }
  try {
    WinHttpSession session(ep);
    unsigned long status = 0;
    std::string etag;
    long long rate_remaining = -1;
    long long rate_reset = -1;
    if (!session.get_json(if_none_match, status, out_body, etag, &rate_remaining, &rate_reset)) {
      out_error = "network request failed";
      return false;
    }
    // 304：内容没变，**不消耗匿名配额**。调用方据此沿用自己的缓存。
    if (status == 304) {
      out_not_modified = true;
      out_body.clear();
      return true;
    }
    if (!is_success_http_status(status)) {
      const std::string limited =
          rate_limit_message(status, rate_remaining, rate_reset, out_body);
      if (!limited.empty()) {
        out_error = limited;  // 限流：给人看的提示，不吐原始 JSON
        out_body.clear();
        return false;
      }
      out_error = "HTTP " + std::to_string(status);
      if (!out_body.empty()) out_error += ": " + out_body;
      out_body.clear();
      return false;
    }
    // ETag 只在这里**返回**，不写回调用方的缓存：调用方必须在成功解析出记录之后
    // 才让它前进，否则会出现「ETag 已更新、记录还是旧的」，下一次 304 就把旧记录
    // 当成「云端最新」（见 http_client.h 的说明）。
    out_new_etag = etag;
    return true;
  } catch (const std::exception& error) {
    out_error = error.what();
    return false;
  }
}

namespace {

// 路径段百分号编码：tag 里出现空格 / # / ? 等字符时必须转义，否则会截断路径。
std::string encode_path_segment(const std::string& text) {
  static const char* kHex = "0123456789ABCDEF";
  std::string out;
  for (unsigned char c : text) {
    const bool unreserved = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                            (c >= '0' && c <= '9') || c == '-' || c == '_' ||
                            c == '.' || c == '~';
    if (unreserved) {
      out.push_back(static_cast<char>(c));
    } else {
      out.push_back('%');
      out.push_back(kHex[c >> 4]);
      out.push_back(kHex[c & 0x0F]);
    }
  }
  return out;
}

}  // namespace

bool github_release_by_tag(const std::string& repo, const std::string& tag,
                           std::string& out_body, std::string& out_error) {
  out_body.clear();
  if (repo.empty() || repo.find('/') == std::string::npos) {
    out_error = "update repo is not configured";
    return false;
  }
  if (tag.empty()) {
    out_error = "release tag is empty";
    return false;
  }
  Endpoint ep;
  if (!parse_endpoint("https://api.github.com/repos/" + repo + "/releases/tags/" +
                          encode_path_segment(tag),
                      ep) ||
      !ep.secure) {
    out_error = "invalid update endpoint";
    return false;
  }
  try {
    WinHttpSession session(ep);
    unsigned long status = 0;
    std::string etag;
    long long rate_remaining = -1;
    long long rate_reset = -1;
    // 不带 If-None-Match：这里要的是「这个 tag 的当前记录」，304 对我们没有意义。
    if (!session.get_json(std::string(), status, out_body, etag, &rate_remaining, &rate_reset)) {
      out_error = "network request failed";
      return false;
    }
    if (!is_success_http_status(status)) {
      const std::string limited =
          rate_limit_message(status, rate_remaining, rate_reset, out_body);
      if (!limited.empty()) {
        out_error = limited;
        out_body.clear();
        return false;
      }
      out_error = "HTTP " + std::to_string(status);
      if (!out_body.empty()) out_error += ": " + out_body;
      out_body.clear();
      return false;
    }
    return true;
  } catch (const std::exception& error) {
    out_error = error.what();
    return false;
  }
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

std::wstring query_response_header(HINTERNET request, const wchar_t* name) {
  // 响应头最多读 4 KiB：Content-Range / ETag 都是短头，避免畸形服务器让客户端
  // 为一条响应头分配无界内存。
  constexpr DWORD kMaxHeaderBytes = 4096;
  DWORD len = 0;
  if (!WinHttpQueryHeaders(request, WINHTTP_QUERY_CUSTOM, name, nullptr, &len,
                           WINHTTP_NO_HEADER_INDEX) &&
      len == 0) {
    return std::wstring();
  }
  if (len == 0 || len > kMaxHeaderBytes) return std::wstring();
  std::wstring value(len / sizeof(wchar_t), L'\0');
  DWORD got = len;
  if (!WinHttpQueryHeaders(request, WINHTTP_QUERY_CUSTOM, name, &value[0], &got,
                           WINHTTP_NO_HEADER_INDEX)) {
    return std::wstring();
  }
  value.resize(got / sizeof(wchar_t));
  while (!value.empty() &&
         (value.back() == L'\0' || value.back() == L'\r' || value.back() == L'\n')) {
    value.pop_back();
  }
  return value;
}

std::string wide_to_utf8(const std::wstring& value) {
  if (value.empty()) return std::string();
  int size = WideCharToMultiByte(CP_UTF8, 0, value.c_str(), -1, nullptr, 0, nullptr, nullptr);
  if (size <= 1) return std::string();
  std::string out(static_cast<std::size_t>(size) - 1, '\0');
  WideCharToMultiByte(CP_UTF8, 0, value.c_str(), -1, &out[0], size, nullptr, nullptr);
  return out;
}

bool truncate_file(HANDLE file, uint64_t& done) {
  LARGE_INTEGER zero{};
  zero.QuadPart = 0;
  if (!SetFilePointerEx(file, zero, nullptr, FILE_BEGIN) || !SetEndOfFile(file)) return false;
  done = 0;
  return true;
}

bool seek_to_end(HANDLE file) {
  LARGE_INTEGER zero{};
  zero.QuadPart = 0;
  return SetFilePointerEx(file, zero, nullptr, FILE_END) != FALSE;
}

bool get_file_size(HANDLE file, uint64_t& size) {
  LARGE_INTEGER value{};
  if (!GetFileSizeEx(file, &value) || value.QuadPart < 0) return false;
  size = static_cast<uint64_t>(value.QuadPart);
  return true;
}

bool wait_before_retry(unsigned int delay_ms, const std::function<bool()>& cancel) {
  while (delay_ms > 0) {
    if (cancel != nullptr && cancel()) return false;
    const unsigned int step = delay_ms < 50 ? delay_ms : 50;
    std::this_thread::sleep_for(std::chrono::milliseconds(step));
    delay_ms -= step;
  }
  return cancel == nullptr || !cancel();
}

enum class AttemptResult { Success, Transient, Fatal };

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

  const download_retry::Config retry_cfg;
  uint64_t done = 0;
  uint64_t total = 0;
  std::string last_etag;
  bool have_etag = false;
  std::string last_reason;
  int attempts = 0;

  // 单次尝试：网络断流返回 Transient，由外层退避后用 Range 续上；
  // 本地写盘失败 / 用户取消 / 体积越界返回 Fatal，重试也没有意义。
  const auto run_attempt = [&](std::string& reason) -> AttemptResult {
    // 没有总长（chunked）时无法可靠续传；已写入的半截只能从头再来。
    if (done > 0 && (total == 0 || done >= total)) {
      if (!truncate_file(file, done)) {
        reason = "disk write failed";
        return AttemptResult::Fatal;
      }
    }
    const bool want_resume = done > 0 && total > 0 && done < total;

    ScopedWinHttp h;
    h.session = WinHttpOpen(L"dormouse/" DORMOUSE_VERSION,
                            WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                            WINHTTP_NO_PROXY_BYPASS, 0);
    // 连接/发送 5s，收包 15s。慢链路每次 attempt 最多卡一个收包超时，
    // 断流后靠下面的重试 + Range 续传恢复，不再把半截文件当成功。
    if (h.session != nullptr) {
      WinHttpSetTimeouts(h.session, 5000, 5000, 15000, 15000);
    }
    if (h.session == nullptr) {
      reason = "network session failed";
      return AttemptResult::Transient;
    }
    h.connect = WinHttpConnect(h.session, ep.host.c_str(), ep.port, 0);
    if (h.connect == nullptr) {
      reason = "network connection failed";
      return AttemptResult::Transient;
    }

    std::wstring headers;
    if (want_resume) {
      headers = L"Range: bytes=" + std::to_wstring(static_cast<unsigned long long>(done)) + L"-\r\n";
    }
    LPCWSTR headers_ptr = WINHTTP_NO_ADDITIONAL_HEADERS;
    DWORD headers_len = 0;
    if (!headers.empty()) {
      headers_ptr = headers.c_str();
      headers_len = static_cast<DWORD>(headers.size());
    }
    h.request = WinHttpOpenRequest(h.connect, L"GET", ep.path.c_str(), nullptr,
                                   WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                   WINHTTP_FLAG_SECURE);
    if (h.request == nullptr ||
        !WinHttpSendRequest(h.request, headers_ptr, headers_len, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(h.request, nullptr)) {
      reason = "network request failed";
      return AttemptResult::Transient;
    }

    DWORD status = 0;
    DWORD status_size = sizeof(status);
    if (!WinHttpQueryHeaders(h.request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_size,
                             WINHTTP_NO_HEADER_INDEX)) {
      reason = "cannot read HTTP status";
      return AttemptResult::Transient;
    }
    if (status == 416) {
      // Range 起点越界（本地文件与服务端版本错位）：清掉半截，下轮从头取。
      if (!truncate_file(file, done)) {
        reason = "disk write failed";
        return AttemptResult::Fatal;
      }
      reason = "range not satisfiable";
      return AttemptResult::Transient;
    }
    if (status != 200 && status != 206) {
      reason = "HTTP " + std::to_string(status);
      return AttemptResult::Transient;
    }

    // 206 的 Content-Length 是本次分片长度，整机体积必须取 Content-Range；
    // 把分片长度当 total 会让续传后的进度与体积校验全部错位。
    uint64_t body_length = 0;
    {
      DWORD len = 0;
      DWORD len_size = sizeof(len);
      if (WinHttpQueryHeaders(h.request,
                              WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER,
                              WINHTTP_HEADER_NAME_BY_INDEX, &len, &len_size,
                              WINHTTP_NO_HEADER_INDEX)) {
        body_length = len;
      }
    }
    const std::string content_range =
        wide_to_utf8(query_response_header(h.request, L"Content-Range"));
    const std::string etag = wide_to_utf8(query_response_header(h.request, L"ETag"));
    uint64_t range_start = 0;
    uint64_t range_end = 0;
    uint64_t range_total = 0;
    const bool has_range = download_retry::parse_content_range(content_range, range_start,
                                                               range_end, range_total);
    const uint64_t declared_total = status == 206 ? (has_range ? range_total : 0) : body_length;

    bool restart = false;
    if (want_resume) {
      if (!download_retry::can_resume(content_range, done, total) ||
          (body_length != 0 && body_length != total - done)) {
        restart = true;  // 服务端忽略 Range 或分片错位：这一轮不能续写
      }
    } else if (status == 206 && (!has_range || range_start != 0)) {
      restart = true;  // 从 0 开始却拿到中间分片，没有可用的前半段
    }
    if (!etag.empty()) {
      if (have_etag && etag != last_etag) restart = true;  // 资源中途换了，不能拼接
      last_etag = etag;
      have_etag = true;
    }
    if (declared_total != 0 && total != 0 && declared_total != total) restart = true;
    if (restart) {
      // 当前响应已经不可用；清空半截，下一轮不带 Range 从头取。
      if (!truncate_file(file, done)) {
        reason = "disk write failed";
        return AttemptResult::Fatal;
      }
      total = declared_total;
      reason = "download restarted after response mismatch";
      return AttemptResult::Transient;
    }

    if (total == 0) total = declared_total;
    if (total != 0 && total > max_bytes) {
      reason = "download too large";
      return AttemptResult::Fatal;
    }
    if (want_resume) {
      uint64_t actual = 0;
      if (!get_file_size(file, actual) || actual != done) {
        if (!truncate_file(file, done)) {
          reason = "disk write failed";
          return AttemptResult::Fatal;
        }
        reason = "local download file size mismatch";
        return AttemptResult::Transient;
      }
      if (!seek_to_end(file)) {
        reason = "disk write failed";
        return AttemptResult::Fatal;
      }
    } else {
      LARGE_INTEGER zero{};
      zero.QuadPart = 0;
      if (!SetFilePointerEx(file, zero, nullptr, FILE_BEGIN)) {
        reason = "disk write failed";
        return AttemptResult::Fatal;
      }
    }

    bool query_failed = false;
    while (true) {
      if (cancel != nullptr && cancel()) {
        reason = "cancelled";
        return AttemptResult::Fatal;
      }
      DWORD avail = 0;
      if (!WinHttpQueryDataAvailable(h.request, &avail)) {
        // 查询失败 ≠ 正常结束（正常结束返回 TRUE 且 avail==0）。记下来，等循环外
        // 结合 Content-Length 判定：收满了才算完整。
        query_failed = true;
        break;
      }
      if (avail == 0) break;
      if (done + avail > max_bytes || (total != 0 && done + avail > total)) {
        reason = "download exceeds size limit";
        return AttemptResult::Fatal;
      }
      std::vector<char> buf(avail);
      DWORD read = 0;
      if (!WinHttpReadData(h.request, buf.data(), avail, &read)) {
        query_failed = true;
        break;
      }
      if (read == 0) break;
      if (total != 0 && done + read > total) {
        reason = "download exceeds expected size";
        return AttemptResult::Fatal;
      }
      DWORD written = 0;
      // WriteFile 第 5 参是 OVERLAPPED*：同步写必须显式给 nullptr（没有默认实参）。
      if (!WriteFile(file, buf.data(), read, &written, nullptr) || written != read) {
        reason = "disk write failed";
        return AttemptResult::Fatal;
      }
      done += read;
      if (progress != nullptr) progress(done, total);
    }

    // 传输完整性：服务器给了 Content-Length 就必须收满。
    // 此前只由 updater 按发布记录的 file_size 兜底，而 file_size 允许为 0（未知）——
    // 那种情况下连接中途断开会把半截 exe 当成下载成功，自替换后直接把安装弄坏。
    if (total != 0) {
      if (done == total) {
        reason.clear();
        return AttemptResult::Success;
      }
      reason = "download incomplete: " + std::to_string(done) + " of " +
               std::to_string(total) + " bytes";
      return AttemptResult::Transient;
    }
    // 没有 Content-Length（分块传输）时只能靠「查询失败」这个信号判断收包异常。
    if (query_failed) {
      reason = "network read failed";
      return AttemptResult::Transient;
    }
    reason.clear();
    return AttemptResult::Success;
  };

  while (true) {
    ++attempts;
    std::string reason;
    const AttemptResult result = run_attempt(reason);
    if (result == AttemptResult::Success) {
      CloseHandle(file);
      return true;
    }
    if (result == AttemptResult::Fatal) return fail(reason);

    last_reason = reason;
    if (!download_retry::has_attempts_left(attempts, retry_cfg)) {
      return fail(last_reason + " after " + std::to_string(attempts) + " attempts");
    }
    const unsigned int delay = download_retry::backoff_ms(attempts, retry_cfg);
    if (!wait_before_retry(delay, cancel)) return fail("cancelled");
  }
}

}  // namespace http_client
