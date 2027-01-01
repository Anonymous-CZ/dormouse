// dormouse 升级推送：云端版本检查 → 提示用户 → 一键下载并自替换。
//
// 数据源：GitHub Releases API（GET /repos/{owner}/{name}/releases/latest，匿名）。
// 3.29.0 起不再经过任何自建后端 —— 发版流水线产出 Release 即自动可达，无需再登记
// 发布记录。资产按**精确文件名**挑选（编译期 DORMOUSE_UPDATE_ASSET），因此升级通道
// 只会拿到与自身构建变体一致的那个 EXE。仓库未编译进二进制时模块整体禁用。
//
// 线程模型：
//  - 单个 std::jthread 常驻工作线程串行处理「检查」「安装」两类任务；
//  - stop_worker() 通过 stop_token 请求停止并 join，支持幂等启停；
//  - 自动检查：启动后延迟数秒首查，此后每 24h 一次；手动检查来自设置页按钮；
//  - 任务完成经 PostMessage(kMsgUpdateReady / kMsgUpdateDone) 唤醒 UI 线程，
//    结果放在互斥保护的槽位里由 UI 线程取走（take_*_result）；
//  - 下载进度用原子量暴露，UI 线程无锁读取绘制进度条。
//
// 自替换（Windows 单文件 exe 的标准做法，无需外部 updater）：
//   下载到 exe 同目录 dormouse.new.exe → 尺寸/哈希校验 →
//   running exe 改名为 dormouse.old.exe（运行中文件允许改名）→
//   new 改名顶上原路径（失败则回滚）→ UI 线程以新二进制重启进程 →
//   新进程启动时 cleanup_previous_version() 清理 .old / .new 遗留，
//   删不掉的（旧进程还活着）由 tick_cleanup() 按 UI 心跳重试到成功。
#pragma once

#include <cstdint>
#include <string>

#include <windows.h>

namespace updater {

// 云端发布信息（GitHub release + 目标资产的字段子集）。
struct ReleaseInfo {
  std::string version;   // 如 "3.3.0"（tag 形如 "v3.3.0"，v 前缀由比较方容忍）
  std::string notes;     // release body，可为空
  std::string url;       // 资产下载直链（已校验为绝对 https 地址）
  uint64_t size = 0;     // 期望字节数，0 = 未知
  std::string sha256;    // 期望哈希（资产 digest 给出时），空则跳过
};

// ---- 纯函数（test_updater 覆盖，无任何外部依赖）----

// "3.3.0" / "v3.3" / "3.3.0.1" → 数值段（缺位补 0），容忍前导空白、v 前缀与
// "-rc1" 之类的预发布后缀（后缀本身不参与比较）。非法输入返回 false。
bool parse_version(const std::string& text, int (&nums)[4]);

// candidate 是否严格大于 current（逐段按数值比较，"3.10.0" > "3.9.0"）。
// 任一解析失败返回 false。
bool is_newer_version(const std::string& candidate, const std::string& current);

// 解析 GitHub Releases API 的单个 release 对象，从 assets 里按**精确文件名**挑出
// asset_name 那一个，填好 version / notes / url / size / sha256。
//
// 为什么必须精确匹配：升级是「下载文件直接改名自替换」，挑错资产等于把用户换成
// 另一个构建变体（例如把离线版换成远控版）。因此宁可解析失败，也不能退化成
// 「随便挑一个 EXE」或「按后缀模糊匹配」。
//
// 以下情况返回 false（error 携带原因）：不是对象、draft / prerelease（/latest 理论上
// 不会返回，但发布后被改成 draft 时要挡住）、缺 tag_name、找不到该资产、
// 资产缺 browser_download_url、下载直链不是 https、digest 不是 sha256 开头。
bool parse_github_release(const std::string& body, const std::string& asset_name,
                          ReleaseInfo& out, std::string& error);

// 相对路径 download_url（"/downloads/x.exe"）按 site_url 拼成绝对地址；
// 已是绝对 https 地址则原样返回；http 明文或无法解析返回空串。
// GitHub 通道下资产直链恒为绝对 https，这个函数退化为一道 https 护栏。
std::string resolve_download_url(const std::string& download_url, const std::string& site_url);

// ---- 发布记录缓存的记账规则（纯逻辑）----
//
// 为什么要有这一层：ETag 与「那份记录」必须同时前进。只让 ETag 前进而记录滞后时，
// 下一次请求会拿到 304，客户端于是沿用**旧记录**冒充「云端最新」—— 跨版本升级时
// 就会拿旧版本的体积去核对新版本的文件，表现为「下载的是最新版的，匹配的版本却不对」。
struct ReleaseCache {
  std::string etag;     // 与 record 同一时刻的响应 ETag（只有 record 更新时才前进）
  ReleaseInfo record;   // 缓存下来的那条发布记录
  bool has_record = false;
};

enum class CacheOutcome {
  UseCached,  // 304：沿用缓存里的记录（etag 与记录都没动）
  UseFresh,   // 200 且解析成功：用新记录，etag 同步前进
  Rejected,   // 304 但没有缓存记录 / 200 但解析失败：记录与 etag 都保持不动
};

// 把一次响应并入缓存，返回该用哪份记录。parsed 为 nullptr 表示这次解析失败。
inline CacheOutcome absorb_response(ReleaseCache& cache, bool not_modified,
                                    const std::string& new_etag, const ReleaseInfo* parsed) {
  if (not_modified) {
    return cache.has_record ? CacheOutcome::UseCached : CacheOutcome::Rejected;
  }
  if (parsed == nullptr) return CacheOutcome::Rejected;  // 解析失败：etag 不许前进
  cache.record = *parsed;
  cache.etag = new_etag;
  cache.has_record = true;
  return CacheOutcome::UseFresh;
}

// ---- 发布记录缓存落盘（纯序列化，test_updater 覆盖）----
//
// 为什么要把 ETag 与记录落盘：GitHub 匿名配额只有 60 次/小时/IP，而**命中 304 不消耗
// 配额**。缓存只在内存里时，程序每重启一次，8 秒后那次自动检查就是一次全新 200，白烧
// 一个配额；反复重启（开发调试）再叠加共享出口 IP，很快就把 60 次耗光。落盘后重启首次
// 检查带 If-None-Match，命中 304 即免费。
//
// serialize_cache：has_record 为假时返回空串（没有可缓存的记录）。否则输出 JSON 文本。
// deserialize_cache：解析失败 / 记录不自洽（版本空、直链非 https）时清空 out 并返回
// false —— 宁可重新拉一次（烧一个配额），也不能拿一条坏记录冒充「云端最新」。
std::string serialize_cache(const ReleaseCache& cache);
bool deserialize_cache(const std::string& text, ReleaseCache& out);

// ---- 期望值与实际下载物的版本对齐（纯逻辑）----
//
// 体积 / 哈希这类期望值只有和「文件实际出自哪条记录」对上才有意义。同名资产
// （如 dormouse-paired.exe）在不同版本里都叫这个名字，一旦某个地址上的产物被
// 别的版本覆盖，拿旧记录的体积去核对新文件必然对不上。
enum class VersionAlign {
  Match,    // 版本一致：记录里的体积 / 哈希就是这份文件的
  Newer,    // 文件比记录新：按文件自己的版本重新取一份记录来核对
  Older,    // 文件比记录旧：地址上的产物被旧版本覆盖了，装上去等于降级
  Unknown,  // 版本读不出来或不是版本号：按原记录核对（体积 / 哈希仍能兜底）
};

inline VersionAlign align_versions(const std::string& record_version,
                                    const std::string& file_version) {
  int record_nums[4] = {0, 0, 0, 0};
  int file_nums[4] = {0, 0, 0, 0};
  if (!parse_version(record_version, record_nums) || !parse_version(file_version, file_nums)) {
    return VersionAlign::Unknown;
  }
  for (int i = 0; i < 4; ++i) {
    if (file_nums[i] != record_nums[i]) {
      return file_nums[i] > record_nums[i] ? VersionAlign::Newer : VersionAlign::Older;
    }
  }
  return VersionAlign::Match;
}

// 读 PE 版本资源里的文件版本（如 "3.37.0"）；读不到返回 false（out_version 不变）。
// 用途：核对「下载到的文件」到底是哪个版本 —— 版本对不上时，体积 / 哈希就无从谈起。
bool read_exe_version(const std::wstring& path, std::string& out_version);

// ---- 模块开关 ----

// 升级推送可用（GitHub 仓库与资产名已编译进二进制，且本构建是远控变体）。
// 离线构建必须为 false：否则它会去下载 paired EXE，把一个纯离线用户悄悄换成
// 带远控的构建（见 updater.cpp 里 enabled() 的说明）。
bool enabled();

// ---- 工作线程 ----

// 启动（幂等）。msg_hwnd/msg_ready/msg_done 由 window.cpp 传入。
// cache_path：发布记录缓存（ETag + 记录）落盘位置，通常
// config_store::data_file_path(L"update_cache.json")。传空则不落盘（退化为纯内存缓存）。
void start_worker(HWND msg_hwnd, UINT msg_ready, UINT msg_done, const std::wstring& cache_path);

// 停止并 join（幂等）。窗口销毁、消息循环结束前调用；下载在块间检查 stop_token。
void stop_worker();

// 手动请求一次检查（设置页「检查更新」按钮）。
void request_check();

// 请求执行下载 + 校验 + 自替换（升级对话框「立即升级」）。
// info 只是 UI 里的缓存快照：工作线程在真正下载前会重新拉一次发布记录
// （资产是固定文件名，缓存里的 file_size / sha256 在跨版本升级时必然过期），
// 用云端最新记录覆盖它；拉取失败才退回用 info。
void request_install(const ReleaseInfo& info);

// ---- 结果消费（仅 UI 线程调用）----

struct CheckOutcome {
  bool found_newer = false;
  ReleaseInfo release;
  std::string error;  // 网络或解析错误摘要（found_newer=false 时可能有值）
};

// 取走一条待处理的检查结果（无则返回 false）。
bool take_check_result(CheckOutcome& out);

struct InstallOutcome {
  bool ok = false;
  std::string error;
  // 安装前重拉到的发布记录（version 为空表示没拉成功、沿用了 UI 缓存）。
  // UI 侧用它刷新对话框与设置页显示的版本号与体积。
  ReleaseInfo release;
};

// 取走一条待处理的安装结果（无则返回 false）。
bool take_install_result(InstallOutcome& out);

// 下载进度（原子读，供 UI 线程绘制；total=0 表示体积未知）。
uint64_t progress_done();
uint64_t progress_total();

// 自替换已完成、UI 线程确认安装成功后调用：以新二进制重启本程序
// （带 --updated 参数，新进程启动时会弹「已升级」Toast）。
bool launch_replaced_binary();

// 进程启动时调用一次：清理上次升级遗留的 dormouse.old.exe /
// dormouse.new.exe，并在仍有残留时开启重试窗口（配合 tick_cleanup）。
// 删除失败静默：可能被杀软短暂占用，也可能旧进程还没退出（见 tick_cleanup）。
void cleanup_previous_version();

// 升级残留清理的一拍，由 UI 线程的心跳调用（kTimerUI；前台 200ms / 后台 1s，
// 见 gui/paint_cadence.h）：
// 为什么必须重试——新进程起来时旧进程往往还活着，而 .old 正是它的映像
// （Windows 只允许给运行中的映像改名、不允许删除），启动那一次删除必然失败；
// 旧进程随后退出，这一拍再删即可成功。成功或无残留立即停止，不做无谓重试。
//
// 调用方必须在安装期间跳过（UiState::update::installing 为真时不调用）：
// 自替换进行中 .old 是回滚副本 —— 第二步改名失败要靠它把原 exe 还原回来。
void tick_cleanup();

}  // namespace updater
