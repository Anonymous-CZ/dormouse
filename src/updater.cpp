// dormouse 升级推送实现。头文件有线程模型与自替换流程的完整说明。
#include "updater.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <mutex>
#include <stop_token>
#include <thread>
#include <vector>

#include <windows.h>
#include <winver.h>

#include "crypto.h"
#include "http_client.h"
#include "nlohmann/json.hpp"
#include "version.h"

namespace updater {

// ---- 纯函数 ----

bool parse_version(const std::string& text, int (&nums)[4]) {
  nums[0] = nums[1] = nums[2] = nums[3] = 0;

  // 发布记录是人工录入的（数据库里既有 "2.1.1" 也可能被写成 "v3.3.0"），
  // 因此这里刻意宽容：前导空白、v 前缀、预发布后缀（"-rc1"）都接受；
  // 但明显不是版本号的东西（"2026 年 9 月"、"latest"、"3.x"）必须拒绝 ——
  // 把垃圾串解析成 0.0.0 会让「有新版」永久误报。
  std::size_t i = 0;
  while (i < text.size() && (text[i] == ' ' || text[i] == '\t')) ++i;
  if (i < text.size() && (text[i] == 'v' || text[i] == 'V')) ++i;
  if (i >= text.size() || text[i] < '0' || text[i] > '9') return false;

  int slot = 0;
  while (i < text.size()) {
    unsigned long long value = 0;
    while (i < text.size() && text[i] >= '0' && text[i] <= '9') {
      value = value * 10 + static_cast<unsigned>(text[i] - '0');
      if (value > 100000000ULL) return false;  // 数字段长得不像版本号
      ++i;
    }
    if (slot < 4) nums[slot] = static_cast<int>(value);  // 超出的段忽略（只比较前四段）
    ++slot;
    if (i >= text.size()) return true;
    if (text[i] != '.') break;  // 段落分隔之外：交给下面的后缀白名单
    ++i;
    if (i >= text.size() || text[i] < '0' || text[i] > '9') return false;  // "3." / "3..1"
  }
  if (i >= text.size()) return true;
  if (text[i] == '-' || text[i] == '+') return true;  // 预发布 / 构建后缀
  // 只允许纯尾随空白（" 3.3.0 "）；"3.1 abc" 这种夹带内容的串一律拒绝。
  for (std::size_t k = i; k < text.size(); ++k) {
    if (text[k] != ' ' && text[k] != '\t') return false;
  }
  return true;
}

bool is_newer_version(const std::string& candidate, const std::string& current) {
  int a[4] = {0, 0, 0, 0};
  int b[4] = {0, 0, 0, 0};
  if (!parse_version(candidate, a) || !parse_version(current, b)) return false;
  for (int i = 0; i < 4; ++i) {
    if (a[i] != b[i]) return a[i] > b[i];
  }
  return false;
}

namespace {

// 从 GitHub release 对象里挑出 asset_name 对应的资产并填好 ReleaseInfo。
bool release_from_github(const nlohmann::json& obj, const std::string& asset_name,
                         ReleaseInfo& out, std::string& error) {
  if (!obj.is_object()) {
    error = "release entry is not an object";
    return false;
  }
  // /releases/latest 只返回非 draft、非 prerelease 的记录，正常不会命中这两条；
  // 但发布后被改回 draft / 标成预发布时会命中，必须挡住 —— 否则会把一个不该发的
  // 版本推给用户。
  if (obj.contains("draft") && obj.at("draft").is_boolean() && obj.at("draft").get<bool>()) {
    error = "latest release is a draft";
    return false;
  }
  if (obj.contains("prerelease") && obj.at("prerelease").is_boolean() &&
      obj.at("prerelease").get<bool>()) {
    error = "latest release is a prerelease";
    return false;
  }
  if (!obj.contains("tag_name") || !obj.at("tag_name").is_string() ||
      obj.at("tag_name").get<std::string>().empty()) {
    error = "missing tag_name";
    return false;
  }
  out.version = obj.at("tag_name").get<std::string>();
  out.notes.clear();
  if (obj.contains("body") && obj.at("body").is_string()) {
    out.notes = obj.at("body").get<std::string>();
  }

  // 资产按**精确文件名**挑（见 updater.h 的说明：挑错资产等于把用户换成另一个变体）。
  const nlohmann::json* asset = nullptr;
  if (obj.contains("assets") && obj.at("assets").is_array()) {
    for (const auto& candidate : obj.at("assets")) {
      if (!candidate.is_object() || !candidate.contains("name") ||
          !candidate.at("name").is_string()) {
        continue;
      }
      if (candidate.at("name").get<std::string>() == asset_name) {
        asset = &candidate;
        break;
      }
    }
  }
  if (asset == nullptr) {
    error = "asset not found in release: " + asset_name;
    return false;
  }
  if (!asset->contains("browser_download_url") ||
      !asset->at("browser_download_url").is_string()) {
    error = "asset has no browser_download_url";
    return false;
  }
  out.url = asset->at("browser_download_url").get<std::string>();

  out.size = 0;
  if (asset->contains("size") && asset->at("size").is_number()) {
    const double sz = asset->at("size").get<double>();
    out.size = sz > 0 ? static_cast<uint64_t>(sz) : 0;
  }

  // digest 形如 "sha256:<hex>"。其它算法（未来可能出现）一律不认：宁可跳过校验，
  // 也不能拿一个非 sha256 的值去和本地 sha256 比 —— 那会恒定报「sha256 mismatch」。
  out.sha256.clear();
  if (asset->contains("digest") && asset->at("digest").is_string()) {
    const std::string digest = asset->at("digest").get<std::string>();
    const std::string prefix = "sha256:";
    if (digest.size() > prefix.size() && digest.compare(0, prefix.size(), prefix) == 0) {
      out.sha256 = digest.substr(prefix.size());
    }
  }
  return true;
}

}  // namespace

bool parse_github_release(const std::string& body, const std::string& asset_name,
                          ReleaseInfo& out, std::string& error) {
  if (asset_name.empty()) {
    error = "asset name is not configured";
    return false;
  }
  try {
    const nlohmann::json j = nlohmann::json::parse(body);
    if (!j.is_object()) {
      error = "unexpected release json shape";
      return false;
    }
    return release_from_github(j, asset_name, out, error);
  } catch (const std::exception& e) {
    error = std::string("json parse failed: ") + e.what();
    return false;
  }
}

std::string resolve_download_url(const std::string& download_url, const std::string& site_url) {
  if (download_url.rfind("https://", 0) == 0) return download_url;
  if (download_url.rfind("http://", 0) == 0) return "";  // 明文拒绝
  if (download_url.empty() || download_url[0] != '/') return "";
  std::string base = site_url;
  while (!base.empty() && base.back() == '/') base.pop_back();
  if (base.rfind("https://", 0) != 0) return "";
  return base + download_url;
}

std::string serialize_cache(const ReleaseCache& cache) {
  if (!cache.has_record) return std::string();
  nlohmann::json j;
  j["etag"] = cache.etag;
  j["record"]["version"] = cache.record.version;
  j["record"]["notes"] = cache.record.notes;
  j["record"]["url"] = cache.record.url;
  j["record"]["size"] = cache.record.size;
  j["record"]["sha256"] = cache.record.sha256;
  return j.dump();
}

bool deserialize_cache(const std::string& text, ReleaseCache& out) {
  out = ReleaseCache{};
  if (text.empty()) return false;
  const nlohmann::json j = nlohmann::json::parse(text, nullptr, false);
  if (j.is_discarded() || !j.is_object()) return false;
  if (!j.contains("record") || !j.at("record").is_object()) return false;
  const auto& r = j.at("record");
  if (!r.contains("version") || !r.at("version").is_string()) return false;
  ReleaseInfo info;
  info.version = r.at("version").get<std::string>();
  if (r.contains("notes") && r.at("notes").is_string()) {
    info.notes = r.at("notes").get<std::string>();
  }
  if (!r.contains("url") || !r.at("url").is_string()) return false;
  info.url = r.at("url").get<std::string>();
  if (r.contains("size") && r.at("size").is_number()) {
    const double sz = r.at("size").get<double>();
    info.size = sz > 0 ? static_cast<uint64_t>(sz) : 0;
  }
  if (r.contains("sha256") && r.at("sha256").is_string()) {
    info.sha256 = r.at("sha256").get<std::string>();
  }
  // 记录必须自洽：版本非空、直链是 https。否则当损坏处理，宁可不带缓存重拉。
  if (info.version.empty() || resolve_download_url(info.url, "").empty()) {
    out = ReleaseCache{};
    return false;
  }
  out.record = info;
  out.has_record = true;
  if (j.contains("etag") && j.at("etag").is_string()) {
    out.etag = j.at("etag").get<std::string>();
  }
  return true;
}

// 读 PE 版本资源里的文件版本（如 "3.37.0"）。
// 为什么需要它：体积 / 哈希这类期望值只有和「文件实际出自哪条发布记录」对上才有
// 意义。同名资产（dormouse-paired.exe）在每个版本里都叫这个名字，一旦某个地址上
// 的产物被别的版本覆盖，按旧记录的体积核对新文件必然对不上 —— 先读出文件自己的
// 版本号，才知道该拿哪条记录去核对。
// 读不到（文件没有版本资源 / 不是 PE）返回 false，调用方按「版本未知」处理。
bool read_exe_version(const std::wstring& path, std::string& out_version) {
  out_version.clear();
  const DWORD handle_size = GetFileVersionInfoSizeW(path.c_str(), nullptr);
  if (handle_size == 0) return false;
  std::vector<unsigned char> buffer(handle_size);
  if (!GetFileVersionInfoW(path.c_str(), 0, handle_size, buffer.data())) return false;
  VS_FIXEDFILEINFO* info = nullptr;
  UINT info_size = 0;
  if (!VerQueryValueW(buffer.data(), L"\\", reinterpret_cast<LPVOID*>(&info), &info_size) ||
      info == nullptr || info_size == 0) {
    return false;
  }
  // 版本资源的四段是 major.minor.build.revision，MSVC 把 major/minor 打包在
  // dwFileVersionMS（高 16 位 major、低 16 位 minor），build/revision 打包在
  // dwFileVersionLS（高 16 位 build、低 16 位 revision）。
  const unsigned long major = static_cast<unsigned long>(info->dwFileVersionMS >> 16);
  const unsigned long minor = static_cast<unsigned long>(info->dwFileVersionMS & 0xFFFF);
  const unsigned long build = static_cast<unsigned long>(info->dwFileVersionLS >> 16);
  const unsigned long revision = static_cast<unsigned long>(info->dwFileVersionLS & 0xFFFF);
  char text[32] = {0};
  if (revision == 0) {
    // 本项目的版本号是三段（x.y.z），第四段恒为 0：按三段输出，
    // 才能与 tag（v3.37.1）以及 DORMOUSE_VERSION 直接对上。
    std::snprintf(text, sizeof(text), "%lu.%lu.%lu", major, minor, build);
  } else {
    std::snprintf(text, sizeof(text), "%lu.%lu.%lu.%lu", major, minor, build, revision);
  }
  out_version = text;
  return true;
}

// ---- 模块开关 ----

bool enabled() {
  // 刻意**不**只看仓库是否配置：升级是「下载文件改名自替换」，一个离线构建一旦拿到
  // 升级模块，就会去下载 paired EXE 把用户悄悄换成带远控的构建。因此这里要求本构建
  // 本身就是远控变体（DORMOUSE_REMOTE 由 CMake 在 supabase 后端时定义）。
#ifndef DORMOUSE_REMOTE
  return false;
#else
  const char* repo = DORMOUSE_UPDATE_REPO;
  const char* asset = DORMOUSE_UPDATE_ASSET;
  return repo != nullptr && repo[0] != '\0' && asset != nullptr && asset[0] != '\0';
#endif
}

// ---- 工作线程 ----

namespace {

// 自动检查节拍：启动后 8s 首查（避开启动网络风暴），之后每 24h 一次。
constexpr int64_t kFirstCheckDelayMs = 8000;
constexpr int64_t kCheckIntervalMs = 24LL * 3600 * 1000;
// 下载体积上限：dormouse 静态链接产物约 1MB，留 10 倍余量。
constexpr uint64_t kMaxDownloadBytes = 10ULL * 1024 * 1024;

struct Job {
  enum class Type { Check, Install } type = Type::Check;
  ReleaseInfo install;  // 仅 Install 使用
};

std::mutex g_mutex;
std::condition_variable g_cv;
std::deque<Job> g_jobs;
std::jthread g_thread;
bool g_thread_started = false;
HWND g_msg_hwnd = nullptr;
UINT g_msg_ready = 0;
UINT g_msg_done = 0;

CheckOutcome g_check_result;
bool g_check_pending = false;
InstallOutcome g_install_result;
bool g_install_pending = false;

std::atomic<uint64_t> g_progress_done{0};
std::atomic<uint64_t> g_progress_total{0};

// 发布记录的 ETag 与上一次解析结果（仅工作线程读写，无需加锁）。
// 为什么值得缓存：GitHub 匿名配额只有 60 次/小时/IP，而 304 响应**不消耗配额**。
// 缓存 ETag 后，版本没变的那些检查（24h 自动检查的大多数）全部走 304，
// 相当于把配额压力降到接近零；只有真的发了新版才会拿到新 body。
//
// ETag 与记录必须**同时**前进：只让 ETag 前进（解析失败时）会让下一次 304 沿用
// 旧记录冒充「云端最新」，跨版本升级就会拿旧版本的体积去核对新版本的文件。
// 记账规则见 updater.h 的 absorb_response。
ReleaseCache g_cache;

// 缓存落盘位置（start_worker 时由 window.cpp 传入；空 = 不落盘）。仅工作线程读写。
std::wstring g_cache_path;

// 「检查」在途/排队标志：用于合并连点（见 request_check 的说明）。工作线程在每次
// 检查开始前置真、结束置假；request_check 若发现已为真则直接丢弃这次请求。
std::atomic<bool> g_check_in_flight{false};

// 把当前 g_cache 原子落盘（先写 .tmp 再改名，写一半掉电不会留下半截文件）。
// 失败静默：缓存只是省配额，写不进去最多下次重启烧一个配额，不影响功能。
void write_cache_file(const std::wstring& path) {
  if (path.empty() || !g_cache.has_record) return;
  const std::string text = serialize_cache(g_cache);
  if (text.empty()) return;
  const std::wstring tmp = path + L".tmp";
  HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                         FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f == INVALID_HANDLE_VALUE) return;
  DWORD written = 0;
  const bool ok =
      WriteFile(f, text.data(), static_cast<DWORD>(text.size()), &written, nullptr) &&
      written == static_cast<DWORD>(text.size());
  CloseHandle(f);
  if (!ok) {
    DeleteFileW(tmp.c_str());
    return;
  }
  MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
}

// 从落盘文件恢复 g_cache（损坏 / 不存在则保持空缓存）。仅工作线程启动时调用。
void load_cache_file(const std::wstring& path) {
  if (path.empty()) return;
  HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                         FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f == INVALID_HANDLE_VALUE) return;
  std::string text;
  char buf[65536];
  for (;;) {
    DWORD read = 0;
    if (!ReadFile(f, buf, sizeof(buf), &read, nullptr) || read == 0) break;
    text.append(buf, buf + read);
  }
  CloseHandle(f);
  ReleaseCache loaded;
  if (deserialize_cache(text, loaded)) g_cache = loaded;
}

// 升级残留清理的重试窗口：0 = 无残留/已放弃，非 0 = 截止时刻（epoch_ms 基准）。
// 只在 UI 线程读写（updater 工作线程不碰它），见 updater.h 的 tick_cleanup 说明。
// 为什么需要「重试」而不是删一次就算：新进程刚起来时旧进程往往还活着，而
// dormouse.old.exe 正是旧进程的映像 —— Windows 允许给运行中的映像改名、
// 不允许删除，于是启动那一次删除必然失败；旧进程退出前后的收尾还要 join 工作
// 线程（可能正卡在一次 HTTP 请求或 DDC 读上），耗时数秒到数十秒不等。
int64_t g_cleanup_deadline_ms = 0;
// 重试窗口上限：足够覆盖旧进程的收尾（含在建网络请求），又不至于让一个删不掉的
// 文件（杀软长期锁定）把 5Hz 的删除调用永远挂着。
constexpr int64_t kCleanupRetryWindowMs = 5 * 60 * 1000;

// Unix epoch 毫秒（本地实现，避免为单测拖入 power.cpp 依赖）。
int64_t epoch_ms() {
  FILETIME ft{};
  GetSystemTimeAsFileTime(&ft);
  ULARGE_INTEGER u;
  u.LowPart = ft.dwLowDateTime;
  u.HighPart = ft.dwHighDateTime;
  return static_cast<int64_t>(u.QuadPart / 10000) - 11644473600000LL;
}

// exe 完整路径（进程生命周期内不变；失败返回空串）。
std::wstring exe_path_cached() {
  wchar_t exe[MAX_PATH] = {0};
  const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
  if (n == 0 || n >= MAX_PATH) return std::wstring();
  return std::wstring(exe, n);
}

void deliver_check(const CheckOutcome& oc) {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (!g_thread_started) return;  // stop_worker 已开始：不再发布迟到结果 / 回投
  g_check_result = oc;
  g_check_pending = true;
  if (g_msg_hwnd != nullptr) PostMessageW(g_msg_hwnd, g_msg_ready, 0, 0);
}

void deliver_install(const InstallOutcome& oc) {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (!g_thread_started) return;  // stop_worker 已开始：不再发布迟到结果 / 回投
  g_install_result = oc;
  g_install_pending = true;
  if (g_msg_hwnd != nullptr) PostMessageW(g_msg_hwnd, g_msg_done, 0, 0);
}

// 拉一次最新发布记录并解析（工作线程）。成功时填好 out（含 https 护栏）。
// 失败返回 false，error 携带原因。ETag 命中（304）时直接复用上次解析结果。
bool fetch_latest_release(ReleaseInfo& out, std::string& error) {
  std::string body;
  std::string new_etag;
  bool not_modified = false;
  if (!http_client::github_latest_release(DORMOUSE_UPDATE_REPO, g_cache.etag, not_modified,
                                         body, new_etag, error)) {
    return false;
  }
  // 先解析，再决定要不要让 ETag 前进：解析失败时 ETag 必须原地不动，否则下一次
  // 304 会让客户端沿用旧记录，把旧版本当成「云端最新」（见 updater.h 的记账规则）。
  ReleaseInfo rel;
  std::string parse_error;
  bool parsed = false;
  if (!not_modified) {
    parsed = parse_github_release(body, DORMOUSE_UPDATE_ASSET, rel, parse_error);
    if (parsed) {
      rel.url = resolve_download_url(rel.url, "");
      if (rel.url.empty()) {
        // 资产直链不是 https：拒绝安装。不按「无更新」吞掉 —— 这不是「有意停更」，
        // 而是发布产物有问题，必须让用户看得见。
        error = "asset download url must be https";
        return false;
      }
    }
  }
  const CacheOutcome outcome =
      absorb_response(g_cache, not_modified, new_etag, parsed ? &rel : nullptr);
  if (outcome == CacheOutcome::Rejected) {
    if (not_modified) {
      // 理论上不会发生（首次请求必然 200），但 ETag 是服务端给的，真出现了说明
      // 服务端行为异常 —— 报出来比静默当「无更新」安全。
      error = "release not modified but no cached record";
    } else {
      error = parse_error.empty() ? "release parse failed" : parse_error;
    }
    return false;
  }
  // 只有真正拿到新记录（UseFresh）才落盘：304（UseCached）无变化，Rejected 更不能写。
  if (outcome == CacheOutcome::UseFresh) write_cache_file(g_cache_path);
  out = g_cache.record;
  return true;
}

// 按**指定版本**取一条发布记录（GET /releases/tags/{tag}）。
// 用途：下载到的文件版本与手里的记录对不上时，用它把期望值（体积 / 哈希）换成
// 实际那个版本的 —— 期望值必须与文件出自同一条记录，否则核对的是另一个版本的数据。
bool fetch_release_by_version(const std::string& version, ReleaseInfo& out,
                              std::string& error) {
  if (version.empty()) {
    error = "empty version";
    return false;
  }
  // 本仓库的 tag 形如 "v3.37.0"；也兼容不带 v 的写法（两种都试，404 再换下一个）。
  const std::string candidates[] = {"v" + version, version};
  std::string last_error;
  for (const std::string& tag : candidates) {
    std::string body;
    if (!http_client::github_release_by_tag(DORMOUSE_UPDATE_REPO, tag, body, last_error)) {
      continue;
    }
    ReleaseInfo rel;
    std::string parse_error;
    if (!parse_github_release(body, DORMOUSE_UPDATE_ASSET, rel, parse_error)) {
      last_error = parse_error;
      continue;
    }
    rel.url = resolve_download_url(rel.url, "");
    if (rel.url.empty()) {
      last_error = "asset download url must be https";
      continue;
    }
    out = rel;
    return true;
  }
  error = last_error.empty() ? ("no release record for v" + version) : last_error;
  return false;
}

// 一次云端版本检查（工作线程）。
void perform_check() {
  CheckOutcome oc;
  ReleaseInfo rel;
  std::string err;
  if (!fetch_latest_release(rel, err)) {
    oc.error = err;
  } else {
    oc.found_newer = is_newer_version(rel.version, DORMOUSE_VERSION);
    oc.release = rel;
  }
  deliver_check(oc);
}

// 读回整个已下载文件并计算 SHA-256（产物 MB 级，整读可接受）。
bool file_sha256_hex(const std::wstring& path, std::string& out_hex) {
  HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f == INVALID_HANDLE_VALUE) return false;
  std::string data;
  char buf[65536];
  for (;;) {
    DWORD read = 0;
    if (!ReadFile(f, buf, sizeof(buf), &read, nullptr)) {
      CloseHandle(f);
      return false;
    }
    if (read == 0) break;  // EOF（ReadFile 返回 TRUE 且读数为 0）
    data.append(buf, buf + read);
  }
  CloseHandle(f);
  out_hex = crypto::sha256_hex(data);
  return true;
}

// 两次改名完成自替换；第二步失败时回滚第一步。
// 运行中的 exe 允许改名、不允许删除/覆盖——这正是用改名而非直接替换的原因。
bool swap_binary(const std::wstring& exe_path, const std::wstring& new_path,
                 std::string& error) {
  const std::wstring old_path = exe_path + L".old";
  DeleteFileW(old_path.c_str());  // 更早一次升级的遗留
  if (!MoveFileW(exe_path.c_str(), old_path.c_str())) {
    error = "cannot rename current binary (running from read-only directory?)";
    return false;
  }
  if (!MoveFileW(new_path.c_str(), exe_path.c_str())) {
    MoveFileW(old_path.c_str(), exe_path.c_str());  // 回滚，保证现场可恢复
    error = "cannot move new binary into place";
    return false;
  }
  return true;
}

// 安装前重新拉取一次发布记录（工作线程）。
// 为什么要重拉：UI 里缓存的 ReleaseInfo 来自最近一次版本检查，而用户可能隔了很久才点
// 「立即升级」（对话框一直挂着、点了「稍后」再从设置页打开、或程序收在托盘里）。资产是
// 固定文件名，期间只要又发过版本，云端那份就已经指向新版，缓存里的 size / sha256
// 全部对不上 —— 直接按缓存下载必然卡在体积/哈希校验，表现就是「跨越多个版本后升级必定失败」。
// 返回 false 表示这次没拉到（网络抖动 / 解析失败 / 地址不可用），调用方沿用缓存继续安装，
// 不让一次抖动把用户已经点下的升级彻底断掉。
bool refresh_release(ReleaseInfo& rel) {
  ReleaseInfo fresh;
  std::string err;
  if (!fetch_latest_release(fresh, err)) return false;
  rel = fresh;
  return true;
}

// 一次安装（工作线程）：刷新发布记录 → 下载 → 校验 → 自替换。
void perform_install(const ReleaseInfo& cached, std::stop_token stop_token) {
  InstallOutcome oc;
  const std::wstring exe_path = exe_path_cached();
  if (exe_path.empty()) {
    oc.error = "cannot locate current binary";
    deliver_install(oc);
    return;
  }
  const std::wstring new_path = exe_path + L".new";

  // 安装前重拉发布记录（见 refresh_release 的说明）：跨版本升级时缓存里的
  // url / size / 版本号都已过期，必须换成云端最新那份。
  ReleaseInfo rel = cached;
  if (refresh_release(rel)) {
    oc.release = rel;  // 交给 UI 刷新对话框与设置页显示的版本号
    if (!is_newer_version(rel.version, DORMOUSE_VERSION)) {
      // 云端最新记录已经不高于本机：发布被撤回或改错过，硬装等于降级 / 空转。
      oc.error = "云端最新版本为 v" + rel.version + "，不高于当前 v" +
                 DORMOUSE_VERSION + "，本次升级已取消，请重新检查更新";
      deliver_install(oc);
      return;
    }
  }

  g_progress_done.store(0, std::memory_order_relaxed);
  g_progress_total.store(rel.size, std::memory_order_relaxed);

  std::string err;
  if (!http_client::https_download(
          rel.url, new_path, kMaxDownloadBytes,
          [](uint64_t done, uint64_t total) {
            g_progress_done.store(done, std::memory_order_relaxed);
            if (total != 0) g_progress_total.store(total, std::memory_order_relaxed);
          },
          [stop_token] { return stop_token.stop_requested(); }, err)) {
    oc.error = err;
    DeleteFileW(new_path.c_str());
    deliver_install(oc);
    return;
  }

  // ── 期望值与「实际下载到的那个版本」对齐 ─────────────────────────────────
  // 体积 / 哈希只有和文件实际出自的那条记录配套才有意义。同名资产（dormouse-paired.exe）
  // 在每个版本里都叫这个名字：一旦某个地址上的产物被别的版本覆盖（同名资产被替换），
  // 手里这条记录描述的就是**另一个版本**，拿它的体积去核对新文件必然对不上 ——
  // 而报「体积不符」会把人引到「发布记录与产物不一致」这个错误方向上。
  // 先读下载到的文件自己的版本号：对不上就按实际那个版本重新取一份记录。
  std::string file_version;
  if (read_exe_version(new_path, file_version)) {
    const VersionAlign align = align_versions(rel.version, file_version);
    if (align == VersionAlign::Newer) {
      // 文件比记录新：按文件自己的版本重新取记录，用它的体积 / 哈希去核对。
      ReleaseInfo actual;
      std::string fetch_error;
      if (!fetch_release_by_version(file_version, actual, fetch_error)) {
        oc.error = "下载到的安装包版本为 v" + file_version + "，与发布记录 v" + rel.version +
                   " 不一致，且取不到 v" + file_version +
                   " 的发布记录来核对体积与哈希：" + fetch_error +
                   "（该版本号下的同名资产被换成了别的版本）";
        DeleteFileW(new_path.c_str());
        deliver_install(oc);
        return;
      }
      rel.size = actual.size;
      rel.sha256 = actual.sha256;
      rel.version = actual.version;
      oc.release = rel;
    } else if (align == VersionAlign::Older) {
      // 文件比记录旧：地址上的产物被旧版本覆盖了，装上去等于降级 —— 中止。
      oc.error = "下载到的安装包版本为 v" + file_version + "，低于发布记录 v" + rel.version +
                 "（该地址上的产物已被旧版本覆盖），已中止升级";
      DeleteFileW(new_path.c_str());
      deliver_install(oc);
      return;
    }
  }

  // 对齐之后必须重新确认「装上去的确实更新」：文件版本可能已经变了。
  if (!is_newer_version(rel.version, DORMOUSE_VERSION)) {
    oc.error = "云端最新版本为 v" + rel.version + "，不高于当前 v" + DORMOUSE_VERSION +
               "，本次升级已取消，请重新检查更新";
    DeleteFileW(new_path.c_str());
    deliver_install(oc);
    return;
  }

  // 体积校验（发布记录给出期望值时）。
  // 报错必须把「记录 vs 实际」两个数字都写出来：这个失败几乎总是手里这条记录描述的
  // 版本与站点上的产物不一致（先发记录后换 exe，或反过来换了 exe 没重发记录），
  // 只回一句 "size mismatch" 会让运维完全无从下手。
  if (rel.size != 0) {
    uint64_t actual = 0;
    {
      LARGE_INTEGER sz{};
      HANDLE f = CreateFileW(new_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
      if (f != INVALID_HANDLE_VALUE) {
        if (GetFileSizeEx(f, &sz)) actual = static_cast<uint64_t>(sz.QuadPart);
        CloseHandle(f);
      }
    }
    if (actual == 0) {
      oc.error = "cannot stat downloaded file";
      DeleteFileW(new_path.c_str());
      deliver_install(oc);
      return;
    }
    if (actual != rel.size) {
      oc.error = "安装包体积不符：发布记录 " + std::to_string(rel.size) + " 字节，实际 " +
                 std::to_string(actual) +
                 " 字节（发布记录的 file_size 与站点上的安装包不一致，请在后台「版本发布」重新同步）";
      DeleteFileW(new_path.c_str());
      deliver_install(oc);
      return;
    }
  }

  // 哈希校验（发布记录带 sha256 时）
  if (!rel.sha256.empty()) {
    std::string hex;
    if (!file_sha256_hex(new_path, hex)) {
      oc.error = "cannot hash downloaded file";
      DeleteFileW(new_path.c_str());
      deliver_install(oc);
      return;
    }
    std::string expected = rel.sha256;
    std::transform(expected.begin(), expected.end(), expected.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (hex != expected) {
      oc.error = "sha256 mismatch";
      DeleteFileW(new_path.c_str());
      deliver_install(oc);
      return;
    }
  }

  if (!swap_binary(exe_path, new_path, oc.error)) {
    DeleteFileW(new_path.c_str());
    deliver_install(oc);
    return;
  }
  oc.ok = true;
  deliver_install(oc);
}

void worker_main(std::stop_token stop_token) {
  load_cache_file(g_cache_path);  // 恢复上次的 ETag / 记录，重启后首次检查可命中 304
  int64_t next_auto_check_ms = epoch_ms() + kFirstCheckDelayMs;
  for (;;) {
    Job job;
    bool auto_check = false;
    {
      std::unique_lock<std::mutex> lock(g_mutex);
      for (;;) {
        if (stop_token.stop_requested()) return;
        if (!g_jobs.empty()) break;
        const int64_t now = epoch_ms();
        if (now >= next_auto_check_ms) {
          auto_check = true;
          break;
        }
        // 等到有任务入队或到达自动检查时刻（虚假唤醒由外层 for 重查条件兜住）
        g_cv.wait_until(lock, std::chrono::system_clock::now() +
                                  std::chrono::milliseconds(next_auto_check_ms - now),
                        [&stop_token] { return stop_token.stop_requested() || !g_jobs.empty(); });
      }
      if (!auto_check) {
        job = std::move(g_jobs.front());
        g_jobs.pop_front();
      }
    }

    if (auto_check) {
      g_check_in_flight.store(true);  // 自动检查期间手动点击应被合并掉
      perform_check();
      g_check_in_flight.store(false);
      next_auto_check_ms = epoch_ms() + kCheckIntervalMs;
    } else if (job.type == Job::Type::Check) {
      perform_check();
      g_check_in_flight.store(false);  // request_check 已置真，这里消费掉
    } else {
      perform_install(job.install, stop_token);
    }
  }
}

}  // namespace

void start_worker(HWND msg_hwnd, UINT msg_ready, UINT msg_done,
                  const std::wstring& cache_path) {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (g_thread_started) return;
  g_msg_hwnd = msg_hwnd;
  g_msg_ready = msg_ready;
  g_msg_done = msg_done;
  g_cache_path = cache_path;
  g_check_in_flight.store(false);
  try {
    g_thread = std::jthread([](std::stop_token stop_token) { worker_main(stop_token); });
    g_thread_started = true;
  } catch (const std::system_error&) {
    // 线程创建失败：request_* 退化为空操作（返回值不通知 UI）
  }
}

void stop_worker() {
  std::jthread worker;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_thread_started) return;
    g_thread_started = false;  // 幂等：二次调用直接返回，不会去 join 已搬空的线程
    if (g_thread.joinable()) {
      g_thread.request_stop();
      worker = std::move(g_thread);
    }
    g_jobs.clear();
    g_msg_hwnd = nullptr;
    g_msg_ready = 0;
    g_msg_done = 0;
  }
  g_cv.notify_all();
  if (worker.joinable()) worker.join();
  std::lock_guard<std::mutex> lock(g_mutex);
  g_check_pending = false;
  g_install_pending = false;
  g_check_in_flight.store(false);
  g_check_result = CheckOutcome{};
  g_install_result = InstallOutcome{};
}

void request_check() {
  // 合并连点：已有一次检查在途/排队时直接忽略本次请求，避免一次连点风暴发出多次
  // 请求白耗 GitHub 匿名配额（60 次/小时/IP）。在途那次的结果会照常回投给 UI，用户
  // 仍能看到「正在检查更新 / 有新版 / 已是最新」。标志由工作线程在检查结束时清掉。
  if (g_check_in_flight.exchange(true)) return;
  bool queued = false;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_thread_started) {
      Job job;
      job.type = Job::Type::Check;
      g_jobs.push_back(std::move(job));
      queued = true;
    }
  }
  if (!queued) {
    g_check_in_flight.store(false);
    return;
  }
  g_cv.notify_one();
}

void request_install(const ReleaseInfo& info) {
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_thread_started) return;
    Job job;
    job.type = Job::Type::Install;
    job.install = info;
    g_jobs.push_back(std::move(job));
  }
  g_cv.notify_one();
}

bool take_check_result(CheckOutcome& out) {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (!g_check_pending) return false;
  g_check_pending = false;
  out = g_check_result;
  return true;
}

bool take_install_result(InstallOutcome& out) {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (!g_install_pending) return false;
  g_install_pending = false;
  out = g_install_result;
  return true;
}

uint64_t progress_done() {
  return g_progress_done.load(std::memory_order_relaxed);
}

uint64_t progress_total() {
  return g_progress_total.load(std::memory_order_relaxed);
}

bool launch_replaced_binary() {
  const std::wstring exe = exe_path_cached();
  if (exe.empty()) return false;
  std::wstring cmdline = L"\"" + exe + L"\" --updated";
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};
  if (!CreateProcessW(exe.c_str(), cmdline.data(), nullptr, nullptr, FALSE, 0, nullptr,
                      nullptr, &si, &pi)) {
    return false;
  }
  CloseHandle(pi.hProcess);
  CloseHandle(pi.hThread);
  return true;
}

namespace {

// 删除 .old / .new 残留，返回「是否已无残留」（两个文件都不存在）。
// 判定用属性查询而不是 DeleteFileW 的返回值：删除失败与文件本来就不存在要区分开，
// 否则会把「正常启动、压根没有残留」误判成「清理失败」而白开一个重试窗口。
bool sweep_previous_version(const std::wstring& exe) {
  const std::wstring old_path = exe + L".old";
  const std::wstring new_path = exe + L".new";
  DeleteFileW(old_path.c_str());
  DeleteFileW(new_path.c_str());
  return GetFileAttributesW(old_path.c_str()) == INVALID_FILE_ATTRIBUTES &&
         GetFileAttributesW(new_path.c_str()) == INVALID_FILE_ATTRIBUTES;
}

}  // namespace

void cleanup_previous_version() {
  const std::wstring exe = exe_path_cached();
  if (exe.empty()) return;
  if (sweep_previous_version(exe)) {
    g_cleanup_deadline_ms = 0;  // 正常启动（无残留）：不进重试窗口，零额外开销
    return;
  }
  // 还有残留：正常路径只有「刚自替换完、旧进程尚未退出」这一种情形（.old 被它锁着），
  // 交给 UI 心跳重试，别等到下次启动才清。
  g_cleanup_deadline_ms = epoch_ms() + kCleanupRetryWindowMs;
}

void tick_cleanup() {
  if (g_cleanup_deadline_ms == 0) return;
  const std::wstring exe = exe_path_cached();
  // 删除失败一律静默（杀软短占 / 别的进程打开着）：要么删干净了、要么到点放弃
  // （下次启动时 cleanup_previous_version 还会再来一次），不进 Toast、不写日志。
  if (exe.empty() || sweep_previous_version(exe) || epoch_ms() >= g_cleanup_deadline_ms) {
    g_cleanup_deadline_ms = 0;
  }
}

}  // namespace updater
