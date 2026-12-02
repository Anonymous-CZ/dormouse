// hibernate-ctl 升级推送实现。头文件有线程模型与自替换流程的完整说明。
#include "updater.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

#include <windows.h>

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

// 从 JSON 对象抽取发布字段。
bool release_from_object(const nlohmann::json& obj, ReleaseInfo& out,
                         std::string& error) {
  if (!obj.is_object()) {
    error = "release entry is not an object";
    return false;
  }
  if (!obj.contains("version") || !obj.at("version").is_string() ||
      obj.at("version").get<std::string>().empty()) {
    error = "missing version";
    return false;
  }
  if (!obj.contains("download_url") || !obj.at("download_url").is_string()) {
    error = "missing download_url";
    return false;
  }
  out.version = obj.at("version").get<std::string>();
  out.url = obj.at("download_url").get<std::string>();
  out.notes.clear();
  if (obj.contains("changelog") && obj.at("changelog").is_string()) {
    out.notes = obj.at("changelog").get<std::string>();
  }
  out.size = 0;
  if (obj.contains("file_size") && obj.at("file_size").is_number()) {
    const double sz = obj.at("file_size").get<double>();
    out.size = sz > 0 ? static_cast<uint64_t>(sz) : 0;
  }
  // sha256 当前表里没有此列；字段一旦出现即参与校验（向前兼容）。
  out.sha256.clear();
  if (obj.contains("sha256") && obj.at("sha256").is_string()) {
    out.sha256 = obj.at("sha256").get<std::string>();
  }
  return true;
}

}  // namespace

bool parse_release_json(const std::string& body, ReleaseInfo& out, std::string& error) {
  try {
    const nlohmann::json j = nlohmann::json::parse(body);
    if (j.is_object()) return release_from_object(j, out, error);
    if (j.is_array()) {
      if (j.empty()) {
        error = "empty release list";
        return false;
      }
      return release_from_object(j.front(), out, error);
    }
    error = "unexpected release json shape";
    return false;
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

bool is_empty_release_list(const std::string& body) {
  const size_t b = body.find_first_not_of(" \t\r\n");
  if (b == std::string::npos) return false;  // 空串不是空列表（网络/解析错误）
  const size_t e = body.find_last_not_of(" \t\r\n");
  return body.substr(b, e - b + 1) == "[]";
}

// ---- 模块开关 ----

bool enabled() {
  const char* url = HIBERNATE_CTL_SUPABASE_URL;
  const char* key = HIBERNATE_CTL_SUPABASE_KEY;
  return url != nullptr && url[0] != '\0' && key != nullptr && key[0] != '\0';
}

// ---- 工作线程 ----

namespace {

// 自动检查节拍：启动后 8s 首查（避开启动网络风暴），之后每 24h 一次。
constexpr int64_t kFirstCheckDelayMs = 8000;
constexpr int64_t kCheckIntervalMs = 24LL * 3600 * 1000;
// 下载体积上限：hibernate-ctl 静态链接产物约 1MB，留 10 倍余量。
constexpr uint64_t kMaxDownloadBytes = 10ULL * 1024 * 1024;

struct Job {
  enum class Type { Check, Install } type = Type::Check;
  ReleaseInfo install;  // 仅 Install 使用
};

std::mutex g_mutex;
std::condition_variable g_cv;
std::deque<Job> g_jobs;
std::thread g_thread;
bool g_thread_started = false;
bool g_stopping = false;
HWND g_msg_hwnd = nullptr;
UINT g_msg_ready = 0;
UINT g_msg_done = 0;

CheckOutcome g_check_result;
bool g_check_pending = false;
InstallOutcome g_install_result;
bool g_install_pending = false;

std::atomic<uint64_t> g_progress_done{0};
std::atomic<uint64_t> g_progress_total{0};

// 升级残留清理的重试窗口：0 = 无残留/已放弃，非 0 = 截止时刻（epoch_ms 基准）。
// 只在 UI 线程读写（updater 工作线程不碰它），见 updater.h 的 tick_cleanup 说明。
// 为什么需要「重试」而不是删一次就算：新进程刚起来时旧进程往往还活着，而
// hibernate-ctl.old.exe 正是旧进程的映像 —— Windows 允许给运行中的映像改名、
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

bool worker_running() {
  std::lock_guard<std::mutex> lock(g_mutex);
  return !g_stopping;
}

void deliver_check(const CheckOutcome& oc) {
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_check_result = oc;
    g_check_pending = true;
  }
  if (g_msg_hwnd != nullptr) PostMessageW(g_msg_hwnd, g_msg_ready, 0, 0);
}

void deliver_install(const InstallOutcome& oc) {
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_install_result = oc;
    g_install_pending = true;
  }
  if (g_msg_hwnd != nullptr) PostMessageW(g_msg_hwnd, g_msg_done, 0, 0);
}

// 一次云端版本检查（工作线程）。
void perform_check() {
  CheckOutcome oc;
  std::string body;
  std::string err;
  ReleaseInfo rel;
  if (!http_client::get_latest_release(body, err)) {
    oc.error = err;
  } else if (is_empty_release_list(body)) {
    // 服务端无记录（站点有意停止托管本程序）：按「已是最新版本」处理。
    // 手动检查的提示语落在「已是最新版本」，而不是「检查更新失败：empty release list」。
  } else if (!parse_release_json(body, rel, err)) {
    oc.error = err;
  } else {
    rel.url = resolve_download_url(rel.url, HIBERNATE_CTL_SITE_URL);
    if (rel.url.empty()) {
      // 记录存在但下载地址不可用（站点护栏下该通道只下发合法 https 记录，
      // 地址缺失或相对路径且未配置站点 Origin）：同样按「无更新」处理 ——
      // 宁可漏提示，不可把站点有意停更报成「检查更新失败」。
    } else {
      oc.found_newer = is_newer_version(rel.version, HIBERNATE_CTL_VERSION);
      oc.release = rel;
    }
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
// 「立即升级」（对话框一直挂着、点了「稍后」再从设置页打开、或程序收在托盘里）。发布
// 记录的 download_url 通常是固定文件名（如 /downloads/hibernate-ctl.exe），期间只要又发过
// 版本，站点上的产物就已经被新版覆盖，缓存的 file_size / sha256 全部对不上 —— 直接按缓存
// 下载必然卡在体积校验（「安装包体积不符」），表现就是「跨越多个版本后升级必定失败」。
// 返回 false 表示这次没拉到（网络抖动 / 解析失败 / 地址不可用），调用方沿用缓存继续安装，
// 不让一次抖动把用户已经点下的升级彻底断掉。
bool refresh_release(ReleaseInfo& rel) {
  std::string body;
  std::string err;
  ReleaseInfo fresh;
  if (!http_client::get_latest_release(body, err)) return false;
  if (!parse_release_json(body, fresh, err)) return false;
  fresh.url = resolve_download_url(fresh.url, HIBERNATE_CTL_SITE_URL);
  if (fresh.url.empty()) return false;
  rel = fresh;
  return true;
}

// 一次安装（工作线程）：刷新发布记录 → 下载 → 校验 → 自替换。
void perform_install(const ReleaseInfo& cached) {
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
    if (!is_newer_version(rel.version, HIBERNATE_CTL_VERSION)) {
      // 云端最新记录已经不高于本机：发布被撤回或改错过，硬装等于降级 / 空转。
      oc.error = "云端最新版本为 v" + rel.version + "，不高于当前 v" +
                 HIBERNATE_CTL_VERSION + "，本次升级已取消，请重新检查更新";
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
          [] { return !worker_running(); }, err)) {
    oc.error = err;
    DeleteFileW(new_path.c_str());
    deliver_install(oc);
    return;
  }

  // 体积校验（发布记录给出期望值时）。
  // 报错必须把「记录 vs 实际」两个数字都写出来：这个失败几乎总是发布记录的 file_size
  // 与站点产物不一致（先发记录后换 exe，或反过来换了 exe 没重发记录），只回一句
  // "size mismatch" 会让运维完全无从下手。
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

void worker_main() {
  int64_t next_auto_check_ms = epoch_ms() + kFirstCheckDelayMs;
  for (;;) {
    Job job;
    bool auto_check = false;
    {
      std::unique_lock<std::mutex> lock(g_mutex);
      for (;;) {
        if (g_stopping) return;
        if (!g_jobs.empty()) break;
        const int64_t now = epoch_ms();
        if (now >= next_auto_check_ms) {
          auto_check = true;
          break;
        }
        // 等到有任务入队或到达自动检查时刻（虚假唤醒由外层 for 重查条件兜住）
        g_cv.wait_until(lock, std::chrono::system_clock::now() +
                                  std::chrono::milliseconds(next_auto_check_ms - now));
      }
      if (!auto_check) {
        job = std::move(g_jobs.front());
        g_jobs.pop_front();
      }
    }

    if (auto_check) {
      perform_check();
      next_auto_check_ms = epoch_ms() + kCheckIntervalMs;
    } else if (job.type == Job::Type::Check) {
      perform_check();
    } else {
      perform_install(job.install);
    }
  }
}

}  // namespace

void start_worker(HWND msg_hwnd, UINT msg_ready, UINT msg_done) {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (g_thread_started) return;
  g_msg_hwnd = msg_hwnd;
  g_msg_ready = msg_ready;
  g_msg_done = msg_done;
  try {
    g_thread = std::thread(worker_main);
    g_thread_started = true;
  } catch (const std::system_error&) {
    // 线程创建失败：request_* 退化为空操作（返回值不通知 UI）
  }
}

void stop_worker() {
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_thread_started) return;
    g_stopping = true;
  }
  g_cv.notify_all();
  std::thread worker;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    worker = std::move(g_thread);
    g_thread_started = false;  // 幂等：二次调用直接返回，不会去 join 已搬空的线程
  }
  if (worker.joinable()) worker.join();
}

void request_check() {
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_thread_started) return;
    Job job;
    job.type = Job::Type::Check;
    g_jobs.push_back(std::move(job));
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
