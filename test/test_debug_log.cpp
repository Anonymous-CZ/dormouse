// 防止诊断日志的磁盘写放大回潮：debug_log::append 必须只追加本次这一行，不能再
// 「读全文 → 追加 → 写临时文件 → 原子替换」（日志长到 256KB 时一行就是 256KB 写入，
// 热键诊断一行一次，实测一天放大到 ~300MB 磁盘写）。同时钉死旧的「超过 256KB 直接重来」
// 语义，避免日志无上限增长。临时文件放在当前工作目录（ctest 的 cwd 是 build/，可写），
// 用 PID 区分并发进程，测试结束即删除。
#include "gui/debug_log.h"
#include "gui/async_log_queue.h"

#include <cstdio>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <string>
#include <thread>
#include <vector>

namespace {
int g_fail = 0;
#define CHECK(cond, name) do { if (!(cond)) { std::printf("FAIL: %s\n", name); ++g_fail; } } while (0)

std::string read_all(const std::wstring& path) {
  std::ifstream in(std::filesystem::path(path), std::ios::binary);
  if (!in) return {};
  return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

void write_all(const std::wstring& path, const std::string& text) {
  std::ofstream out(std::filesystem::path(path), std::ios::binary | std::ios::trunc);
  out.write(text.data(), static_cast<std::streamsize>(text.size()));
}

// 文件内容相同不足以证明没有重写：保留旧句柄检查文件身份，并用 IO 字节计数
// 钉死预填 240KiB 后的追加只写新记录（旧实现 32 次就会重写数 MiB）。
void test_append_io(const std::wstring& path) {
  write_all(path, std::string(240 * 1024, 'p'));
  HANDLE original = CreateFileW(path.c_str(), GENERIC_READ,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
  CHECK(original != INVALID_HANDLE_VALUE, "打开原日志句柄");
  if (original == INVALID_HANDLE_VALUE) return;
  BY_HANDLE_FILE_INFORMATION before{}, after{};
  CHECK(GetFileInformationByHandle(original, &before), "读取追加前文件身份");
  IO_COUNTERS io_before{}, io_after{};
  CHECK(GetProcessIoCounters(GetCurrentProcess(), &io_before), "读取追加前 IO 计数");
  for (int i = 0; i < 32; ++i) gui::debug_log::append_line_to_path(path, "small-event");
  CHECK(GetProcessIoCounters(GetCurrentProcess(), &io_after), "读取追加后 IO 计数");
  HANDLE current = CreateFileW(path.c_str(), GENERIC_READ,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
  CHECK(current != INVALID_HANDLE_VALUE, "打开追加后的日志");
  if (current != INVALID_HANDLE_VALUE) {
    CHECK(GetFileInformationByHandle(current, &after), "读取追加后文件身份");
    CHECK(before.dwVolumeSerialNumber == after.dwVolumeSerialNumber &&
          before.nFileIndexHigh == after.nFileIndexHigh && before.nFileIndexLow == after.nFileIndexLow,
          "追加不能以临时文件替换原日志");
    CloseHandle(current);
  }
  CHECK(io_after.WriteTransferCount - io_before.WriteTransferCount < 1024 * 1024,
        "小记录追加不能把已有 240KiB 每次重新写入");
  CloseHandle(original);
}

// 模拟慢磁盘：Sink 阻塞时回调仍可填满有界队列，满后立即丢弃；停止必须排空已接收项。
// 同时验证事件时间戳原样保留、FIFO、重启与线程归属，不依赖真实磁盘速度。
void test_async_writer() {
  using gui::debug_log::AsyncWriter;
  std::promise<void> entered, release;
  auto released = release.get_future().share();
  auto started = entered.get_future();
  const auto caller = std::this_thread::get_id();
  std::thread::id sink_thread;
  std::vector<std::string> delivered;
  AsyncWriter writer([&](const std::wstring& file_name, const std::string& record) {
    if (delivered.empty()) {
      sink_thread = std::this_thread::get_id();
      entered.set_value();
      released.wait_for(std::chrono::seconds(5));
    }
    if (file_name == L"test.log") delivered.push_back(record);
  });
  CHECK(!writer.try_append(L"test.log", "before-start"), "未启动不接收日志");
  CHECK(writer.start(), "启动日志 worker");
  const std::string event = gui::debug_log::make_record("event");
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  bool accepted = false;
  while (!(accepted = writer.try_append(L"test.log", event)) &&
         std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
  CHECK(accepted, "接收首条异步日志");
  const bool in_sink = started.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
  CHECK(in_sink, "worker 取走首条并进入慢 Sink");
  if (in_sink) {
    CHECK(sink_thread != caller, "日志 Sink 必须在独立线程运行");
    for (std::size_t i = 0; i < AsyncWriter::kCapacity; ++i) {
      CHECK(writer.try_append(L"test.log", std::to_string(i)), "慢 Sink 不持队列锁或阻止入队");
    }
    CHECK(!writer.try_append(L"test.log", "overflow"), "队列满时丢弃，不等待写盘");
  }
  release.set_value();
  writer.stop();
  CHECK(!writer.try_append(L"test.log", "after-stop"), "停止后不接收日志");
  if (in_sink) {
    CHECK(delivered.size() == AsyncWriter::kCapacity + 1, "关闭前排空全部已接收记录");
    CHECK(delivered.front() == event, "异步写保留事件时间戳");
    for (std::size_t i = 1; i < delivered.size(); ++i) {
      CHECK(delivered[i] == std::to_string(i - 1), "异步日志保持入队顺序");
    }
  }
  CHECK(writer.start(), "停止后可重新启动");
  writer.stop();
}
}  // namespace

int main() {
  namespace fs = std::filesystem;
  std::error_code ec;
  const fs::path dir = fs::current_path() /
                       ("dormouse-debug-log-test-" + std::to_string(GetCurrentProcessId()));
  fs::remove_all(dir, ec);
  fs::create_directories(dir, ec);
  if (!fs::exists(dir)) {
    std::printf("FAIL: 无法创建测试目录 %s\n", dir.string().c_str());
    return 1;
  }
  const std::wstring path = (dir / L"test.log").wstring();

  // 1) 新建文件：两行按顺序追加，各带时间戳并以 CRLF 结束。
  gui::debug_log::append_line_to_path(path, "first");
  gui::debug_log::append_line_to_path(path, "second");
  std::string text = read_all(path);
  CHECK(text.find("first\r\n") != std::string::npos, "第一次 append 创建文件并写入");
  CHECK(text.find("second\r\n") != std::string::npos, "第二次 append 追加到同一文件");
  CHECK(text.find("first") < text.find("second"), "两次 append 保持先后顺序");
  CHECK(text.rfind("\r\n") + 2 == text.size(), "最后一行以 CRLF 结束");
  CHECK(text.size() > 2 && text[2] == ':' && text[5] == ':' && text[8] == '.' &&
            text[12] == ' ',
        "每行前缀为 HH:MM:SS.mmm 时间戳");

  // 2) 超过 256KB：清空后只保留本次这一行（旧行为也是「写入前大小超过上限就清空」）。
  const std::string huge(gui::debug_log::kMaxLogBytes + 1, 'x');
  write_all(path, huge);
  gui::debug_log::append_line_to_path(path, "after-rotate");
  text = read_all(path);
  CHECK(text.find("after-rotate\r\n") != std::string::npos, "超限后仍写入新行");
  CHECK(text.find('x') == std::string::npos, "超过 256KB 的旧内容被清空");
  CHECK(text.size() < 256, "清空后文件只含本次这一行");

  // 3) 恰好等于上限时按旧语义不清空，只是照常追加。
  write_all(path, std::string(gui::debug_log::kMaxLogBytes, 'y'));
  gui::debug_log::append_line_to_path(path, "at-limit");
  text = read_all(path);
  CHECK(text.size() > gui::debug_log::kMaxLogBytes, "恰好 256KB 时继续追加（未超限）");
  CHECK(text.find("at-limit\r\n") != std::string::npos, "恰好 256KB 时新行仍写入");

  test_append_io(path);
  test_async_writer();

  fs::remove_all(dir, ec);
  if (g_fail != 0) std::printf("%d failure(s)\n", g_fail);
  return g_fail != 0;
}
