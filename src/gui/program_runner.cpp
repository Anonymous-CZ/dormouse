// 软件启停后台执行器实现。线程模型与契约见 program_runner.h。
#include "gui/program_runner.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <utility>

namespace gui {
namespace program_runner {

namespace {

// ── 跨线程共享（全部访问都在 g_mutex 保护下，g_abort 除外） ──
std::mutex g_mutex;
std::condition_variable g_cv;
std::thread g_worker;

bool g_stop = false;
HWND g_hwnd = nullptr;
UINT g_msg_result = 0;

// 工作线程专用的进程 API。无状态，故直接以模块级对象持有；
// 刻意不用 UiState::programs.process_api —— 工作线程不碰 UiState。
program_control::WindowsProcessApi g_api;

// 中断标志：优雅关闭轮询间隙检查，退出路径据此把最长 30s 的等待切成一个轮询间隔。
// 无锁（由工作线程读、UI 线程写），故必须是 atomic。
std::atomic<bool> g_abort{false};

struct Request {
  Kind kind = Kind::Start;
  program_store::ProgramProfile profile;
  std::vector<program_store::ManagedLaunch> launches;
};

std::deque<Request> g_queue;
std::deque<Result> g_results;

void worker_main() {
  for (;;) {
    Request request;
    {
      std::unique_lock<std::mutex> lock(g_mutex);
      g_cv.wait(lock, [] { return g_stop || !g_queue.empty(); });
      if (g_stop) return;
      request = std::move(g_queue.front());
      g_queue.pop_front();
    }

    // 锁外执行系统调用：优雅关闭最长 30s、提权启动在等 UAC，
    // 持锁会让 UI 线程的入队被卡住。
    Result result;
    result.kind = request.kind;
    result.program_id = request.profile.id;
    if (request.kind == Kind::Start) {
      result.launch = g_api.launch(request.profile);
    } else {
      result.stop = program_control::stop(g_api, request.profile, request.launches, &g_abort);
    }

    HWND hwnd = nullptr;
    UINT msg = 0;
    {
      std::lock_guard<std::mutex> lock(g_mutex);
      g_results.push_back(std::move(result));
      hwnd = g_hwnd;
      msg = g_msg_result;
    }
    // 窗口可能已销毁（退出路径与 join 之间）：PostMessageW 失败即丢弃，
    // 结果留在队列里等 stop() 清空。
    if (hwnd && msg) PostMessageW(hwnd, msg, 0, 0);
  }
}

}  // namespace

void start(HWND hwnd, UINT msg_result) {
  std::lock_guard<std::mutex> lock(g_mutex);
  g_hwnd = hwnd;
  g_msg_result = msg_result;
  if (g_worker.joinable()) return;  // 已在运行：只更新回投目标
  g_stop = false;
  g_queue.clear();
  g_results.clear();
  g_abort.store(false, std::memory_order_relaxed);
  g_worker = std::thread(worker_main);
}

void stop() {
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_worker.joinable()) return;
    // 先置中断标志再唤醒：让正在轮询等待关闭的工作线程尽快收手，
    // 否则关窗要等它把 graceful_close_timeout_sec 走完。
    g_abort.store(true, std::memory_order_relaxed);
    g_stop = true;
  }
  g_cv.notify_all();
  g_worker.join();

  std::lock_guard<std::mutex> lock(g_mutex);
  g_stop = false;
  g_queue.clear();
  g_results.clear();
  g_abort.store(false, std::memory_order_relaxed);
  g_hwnd = nullptr;
  g_msg_result = 0;
}

bool running() {
  std::lock_guard<std::mutex> lock(g_mutex);
  return g_worker.joinable();
}

bool request_start(program_store::ProgramProfile profile) {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (!g_worker.joinable()) return false;
  Request request;
  request.kind = Kind::Start;
  request.profile = std::move(profile);
  g_queue.push_back(std::move(request));
  g_cv.notify_all();
  return true;
}

bool request_stop(program_store::ProgramProfile profile,
                  std::vector<program_store::ManagedLaunch> launches) {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (!g_worker.joinable()) return false;
  Request request;
  request.kind = Kind::Stop;
  request.profile = std::move(profile);
  request.launches = std::move(launches);
  g_queue.push_back(std::move(request));
  g_cv.notify_all();
  return true;
}

bool take(Result& out) {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (g_results.empty()) return false;
  out = std::move(g_results.front());
  g_results.pop_front();
  return true;
}

}  // namespace gui::program_runner
}  // namespace gui
