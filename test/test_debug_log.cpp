// 防止诊断日志的磁盘写放大回潮：debug_log::append 必须只追加本次这一行，不能再
// 「读全文 → 追加 → 写临时文件 → 原子替换」（日志长到 256KB 时一行就是 256KB 写入，
// 热键诊断一行一次，实测一天放大到 ~300MB 磁盘写）。同时钉死旧的「超过 256KB 直接重来」
// 语义，避免日志无上限增长。临时文件放在当前工作目录（ctest 的 cwd 是 build/，可写），
// 用 PID 区分并发进程，测试结束即删除。
#include "gui/debug_log.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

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

  fs::remove_all(dir, ec);
  if (g_fail != 0) std::printf("%d failure(s)\n", g_fail);
  return g_fail != 0;
}
