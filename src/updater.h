// hibernate-ctl 升级推送：云端版本检查 → 提示用户 → 一键下载并自替换。
//
// 数据源：Supabase 匿名 RPC get_latest_release('cpp')（与网页下载页同一张
// hibernate_releases 表；后台发布新版本后客户端即可感知）。端点未编译进
// 二进制（离线构建）时模块整体禁用。
//
// 线程模型（与 cloud_link 的 ack worker 同款）：
//  - 单个常驻工作线程串行处理「检查」「安装」两类任务；
//  - 自动检查：启动后延迟数秒首查，此后每 24h 一次；手动检查来自设置页按钮；
//  - 任务完成经 PostMessage(kMsgUpdateReady / kMsgUpdateDone) 唤醒 UI 线程，
//    结果放在互斥保护的槽位里由 UI 线程取走（take_*_result）；
//  - 下载进度用原子量暴露，UI 线程无锁读取绘制进度条。
//
// 自替换（Windows 单文件 exe 的标准做法，无需外部 updater）：
//   下载到 exe 同目录 hibernate-ctl.new.exe → 尺寸/哈希校验 →
//   running exe 改名为 hibernate-ctl.old.exe（运行中文件允许改名）→
//   new 改名顶上原路径（失败则回滚）→ UI 线程以新二进制重启进程 →
//   新进程启动时 cleanup_previous_version() 清理 .old / .new 遗留，
//   删不掉的（旧进程还活着）由 tick_cleanup() 按 UI 心跳重试到成功。
#pragma once

#include <cstdint>
#include <string>

#include <windows.h>

namespace updater {

// 云端发布信息（get_latest_release 返回字段的子集）。
struct ReleaseInfo {
  std::string version;   // 如 "3.3.0"（容忍 "v" 前缀）
  std::string notes;     // changelog，可为空
  std::string url;       // 下载直链（已解析为绝对 https 地址）
  uint64_t size = 0;     // 期望字节数，0 = 未知
  std::string sha256;    // 期望哈希（表里暂无此字段；出现即校验），空则跳过
};

// ---- 纯函数（test_updater 覆盖，无任何外部依赖）----

// "3.3.0" / "v3.3" / "3.3.0.1" → 数值段（缺位补 0），容忍前导空白、v 前缀与
// "-rc1" 之类的预发布后缀（后缀本身不参与比较）。非法输入返回 false。
bool parse_version(const std::string& text, int (&nums)[4]);

// candidate 是否严格大于 current（逐段按数值比较，"3.10.0" > "3.9.0"）。
// 任一解析失败返回 false。
bool is_newer_version(const std::string& candidate, const std::string& current);

// 解析 get_latest_release RPC 响应体。容忍对象与单元素数组两种形态
// （PostgREST 对 RETURNS TABLE 的返回形态依 Accept 头而定），字段缺失报错。
bool parse_release_json(const std::string& body, ReleaseInfo& out, std::string& error);

// 发布列表是否为空（trim 后恰为 "[]"）。站点有意停止托管本程序时
// get_latest_release 返回空集，调用方应按「无更新」处理而不是报错。
// 空串不算空列表（那是网络/解析错误，仍走错误分支）。
bool is_empty_release_list(const std::string& body);

// 相对路径 download_url（"/downloads/x.exe"）按 site_url 拼成绝对地址；
// 已是绝对 https 地址则原样返回；http 明文或无法解析返回空串。
std::string resolve_download_url(const std::string& download_url, const std::string& site_url);

// ---- 模块开关 ----

// 升级推送可用（Supabase 端点已编译进二进制）。
bool enabled();

// ---- 工作线程 ----

// 启动（幂等）。msg_hwnd/msg_ready/msg_done 由 window.cpp 传入。
void start_worker(HWND msg_hwnd, UINT msg_ready, UINT msg_done);

// 停止并 join（幂等）。窗口销毁、消息循环结束前调用；下载在块间检查停止标志。
void stop_worker();

// 手动请求一次检查（设置页「检查更新」按钮）。
void request_check();

// 请求执行下载 + 校验 + 自替换（升级对话框「立即升级」）。
// info 只是 UI 里的缓存快照：工作线程在真正下载前会重新拉一次 get_latest_release
// （download_url 是固定文件名，缓存里的 file_size / sha256 在跨版本升级时必然过期），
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

// 进程启动时调用一次：清理上次升级遗留的 hibernate-ctl.old.exe /
// hibernate-ctl.new.exe，并在仍有残留时开启重试窗口（配合 tick_cleanup）。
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
