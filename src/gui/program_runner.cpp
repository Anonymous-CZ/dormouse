// 软件启停后台执行器实现。线程模型与契约见 program_runner.h。
#include "gui/program_runner.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <stop_token>
#include <thread>
#include <utility>

namespace gui {
namespace program_runner {

namespace {

// ── 跨线程共享（全部访问都在 g_mutex 保护下） ──
std::mutex g_mutex;
std::condition_variable g_cv;

bool g_stopping = false;
HWND g_hwnd = nullptr;
UINT g_msg_result = 0;

// 工作线程专用的进程 API。无状态，故直接以模块级对象持有；
// 刻意不用 UiState::programs.process_api —— 工作线程不碰 UiState。
program_control::WindowsProcessApi g_api;

struct Request {
  Kind kind = Kind::Start;
  program_store::ProgramProfile profile;
  std::vector<program_store::ManagedLaunch> launches;
};

std::deque<Request> g_queue;
std::deque<Result> g_results;

// 声明在全部共享状态之后：静态析构时 jthread 会先于它访问的队列和句柄状态销毁。
std::jthread g_worker;

void worker_main(std::stop_token stop_token) {
  // program_control::stop 仍以 atomic<bool>* 为中断接口。stop_callback 把 jthread 的
  // stop_token 桥接成同一个标志：退出时最长 30s 的等待仍会切到 ≤250ms 的轮询间隔。
  std::atomic<bool> abort{false};
  std::stop_callback on_stop(stop_token, [&abort] {
    abort.store(true, std::memory_order_relaxed);
  });
  for (;;) {
    Request request;
    {
      std::unique_lock<std::mutex> lock(g_mutex);
      g_cv.wait(lock, [&stop_token] {
        return stop_token.stop_requested() || !g_queue.empty();
      });
      if (stop_token.stop_requested()) return;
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
      result.stop = program_control::stop(g_api, request.profile, request.launches, &abort);
    }
    if (stop_token.stop_requested()) return;

    {
      std::lock_guard<std::mutex> lock(g_mutex);
      if (stop_token.stop_requested()) return;
      g_results.push_back(std::move(result));
      // 与 stop() 的 request_stop 同锁串行化：停止开始后不会再回投迟到消息。
      // 窗口可能已销毁（退出路径与 join 之间）：PostMessageW 失败即丢弃。
      if (g_hwnd && g_msg_result) PostMessageW(g_hwnd, g_msg_result, 0, 0);
    }
  }
}

}  // namespace

void start(HWND hwnd, UINT msg_result) {
  std::lock_guard<std::mutex> lock(g_mutex);
  g_hwnd = hwnd;
  g_msg_result = msg_result;
  if (g_worker.joinable()) return;  // 已在运行：只更新回投目标
  g_stopping = false;
  g_queue.clear();
  g_results.clear();
  g_worker = std::jthread([](std::stop_token token) { worker_main(token); });
}

void stop() {
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_worker.joinable()) return;
    g_stopping = true;
    // request_stop 会同步触发 worker 的 stop_callback，把优雅关闭轮询的 abort 置位；
    // 再唤醒等待队列，保证关窗不会被 graceful_close_timeout_sec 拖住。
    g_worker.request_stop();
  }
  g_cv.notify_all();
  g_worker.join();

  std::lock_guard<std::mutex> lock(g_mutex);
  g_stopping = false;
  g_queue.clear();
  g_results.clear();
  g_hwnd = nullptr;
  g_msg_result = 0;
}

bool running() {
  std::lock_guard<std::mutex> lock(g_mutex);
  return g_worker.joinable();
}

bool request_start(program_store::ProgramProfile profile) {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (!g_worker.joinable() || g_stopping) return false;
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
  if (!g_worker.joinable() || g_stopping) return false;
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
