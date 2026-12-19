#include "wake_rtc.h"

#include <windows.h>
#include <sddl.h>

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

#include "wake_rtc_xml.h"

namespace wake_rtc {

const char* const kTaskPrefix = "dormouse-wake-";

namespace {

// 宽字符 ↔ UTF-8（任务 XML 是 UTF-8 文本，文件按 UTF-16 落盘；命令行走宽字符）。
std::string wide_to_utf8(const std::wstring& text) {
  if (text.empty()) return std::string();
  const int count = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, nullptr, 0, nullptr, nullptr);
  if (count <= 1) return std::string();
  std::string out(static_cast<size_t>(count - 1), '\0');
  WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, out.data(), count, nullptr, nullptr);
  return out;
}

std::wstring utf8_to_wide(const std::string& text) {
  if (text.empty()) return std::wstring();
  const int count = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
  if (count <= 1) return std::wstring();
  std::wstring out(static_cast<size_t>(count - 1), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, out.data(), count);
  return out;
}

// 任务 XML 的暂存文件候选（注册完立刻删掉，不留垃圾）。
// 第一个：临时目录。第二个：**程序所在目录** —— 写入失败只在一种情况下发生，但那种情况
// 恰好致命：程序被放在受策略限制的目录里运行时，临时目录与配置目录都可能写不了
// （2026-12-19 实机：程序跑在工作区内，RTC 唤醒因为写不出 XML 而静默没布上）。
// 刻意不依赖配置目录：这个模块要能被单测独立链接（不该拖进 config_store / power）。
std::vector<std::wstring> task_xml_paths() {
  std::vector<std::wstring> paths;
  wchar_t temp[MAX_PATH + 32] = {0};
  const DWORD n = GetTempPathW(MAX_PATH, temp);
  if (n != 0 && n < MAX_PATH) {
    std::wstring path(temp, n);
    path += L"dormouse-wake-task.xml";
    paths.push_back(path);
  }
  wchar_t exe[MAX_PATH] = {0};
  const DWORD m = GetModuleFileNameW(nullptr, exe, MAX_PATH);
  if (m != 0 && m < MAX_PATH) {
    std::wstring path(exe, m);
    const size_t slash = path.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
      path.resize(slash + 1);
      path += L"dormouse-wake-task.xml";
      paths.push_back(path);
    }
  }
  return paths;
}

// 当前用户的 SID。任务计划程序的主体用它 —— 用 SID 而不是「域\用户名」：
// 机器或账户改名后 SID 不变，任务主体不会失效。
std::string current_user_sid() {
  HANDLE token = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return std::string();
  DWORD size = 0;
  GetTokenInformation(token, TokenUser, nullptr, 0, &size);
  std::vector<unsigned char> buffer(size);
  std::string sid;
  if (size > 0 && GetTokenInformation(token, TokenUser, buffer.data(), size, &size)) {
    const auto* user = reinterpret_cast<const TOKEN_USER*>(buffer.data());
    wchar_t* text = nullptr;
    if (ConvertSidToStringSidW(user->User.Sid, &text) != 0) {
      sid = wide_to_utf8(std::wstring(text));
      LocalFree(text);
    }
  }
  CloseHandle(token);
  return sid;
}

// 本程序自身的可执行文件路径（任务到点后执行它）。
std::wstring own_exe_path() {
  wchar_t path[MAX_PATH] = {0};
  const DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
  if (n == 0 || n >= MAX_PATH) return std::wstring();
  return std::wstring(path, n);
}

// 跑一条 schtasks 命令，返回退出码（0 = 成功）。output 收集 stdout/stderr（最多
// max_output 字节；**读取本身不能停**，见下面的说明）。
int run_schtasks(const std::wstring& args, std::string& output, size_t max_output) {
  SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
  HANDLE read_pipe = nullptr;
  HANDLE write_pipe = nullptr;
  // 管道缓冲开大一点：`schtasks /query` 的输出能到几十 KB（机器上任务多时更多），
  // 缓冲小了就得靠子进程阻塞写来限速。
  if (!CreatePipe(&read_pipe, &write_pipe, &sa, 64 * 1024)) return -1;
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
  si.wShowWindow = SW_HIDE;
  si.hStdOutput = write_pipe;
  si.hStdError = write_pipe;
  si.hStdInput = nullptr;
  PROCESS_INFORMATION pi{};
  std::wstring command = L"schtasks.exe " + args;
  // CREATE_NO_WINDOW：不要在桌面上闪一个控制台窗口。
  const BOOL created =
      CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
                     nullptr, &si, &pi);
  if (!created) {
    CloseHandle(read_pipe);
    CloseHandle(write_pipe);
    return -1;
  }
  CloseHandle(write_pipe);
  // **必须把管道读干净**：读到 EOF 为止。中途放弃读取的话，子进程会卡在写管道上
  // （管道缓冲满了它就阻塞），永远不退出 —— 机器上会留下一堆挂着的 schtasks.exe。
  // 只截留前若干字节做摘要，读取本身不能停。
  std::string collected;
  char buf[4096];
  DWORD read = 0;
  while (ReadFile(read_pipe, buf, sizeof(buf), &read, nullptr) && read > 0) {
    if (collected.size() < max_output) {
      collected.append(buf, buf + std::min<size_t>(read, max_output - collected.size()));
    }
  }
  CloseHandle(read_pipe);
  const DWORD waited = WaitForSingleObject(pi.hProcess, 10000);
  if (waited != WAIT_OBJECT_0) {
    // 超时：子进程还活着（多半卡在管道上）。杀掉，绝不留下挂起的 schtasks.exe。
    TerminateProcess(pi.hProcess, 1);
    WaitForSingleObject(pi.hProcess, 2000);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    output = collected;
    return -1;
  }
  DWORD exit_code = 1;
  GetExitCodeProcess(pi.hProcess, &exit_code);
  CloseHandle(pi.hProcess);
  CloseHandle(pi.hThread);
  output = collected;
  return static_cast<int>(exit_code);
}

// 写文件（UTF-16 LE，带 BOM —— 任务计划程序按 XML 声明的编码读）。
bool write_utf16_file(const std::wstring& path, const std::string& text) {
  const int count = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
  if (count <= 1) return false;
  std::wstring wide(static_cast<size_t>(count - 1), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, wide.data(), count);
  HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                         FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f == INVALID_HANDLE_VALUE) return false;
  bool ok = false;
  const unsigned char bom[2] = {0xFF, 0xFE};
  if (WriteFile(f, bom, sizeof(bom), nullptr, nullptr)) {
    ok = WriteFile(f, wide.data(), static_cast<DWORD>(wide.size() * sizeof(wchar_t)), nullptr,
                   nullptr) != FALSE;
  }
  CloseHandle(f);
  return ok;
}

}  // namespace

std::string task_name(const std::string& schedule_id) {
  return std::string(kTaskPrefix) + schedule_id;
}

bool arm(const std::string& schedule_id, int64_t due_epoch_ms, int64_t local_offset_ms,
         std::string& error) {
  const std::wstring exe = own_exe_path();
  if (exe.empty()) {
    error = "cannot locate own executable";
    return false;
  }
  const std::string boundary = wake_rtc_xml::format_boundary(due_epoch_ms, local_offset_ms);
  const std::string xml =
      wake_rtc_xml::build_task_xml(task_name(schedule_id), current_user_sid(), boundary,
                                   wide_to_utf8(exe));
  // 挨个候选路径写：临时目录不可写时退到程序所在目录（见 task_xml_paths 的说明）。
  std::wstring xml_path;
  for (const std::wstring& candidate : task_xml_paths()) {
    if (write_utf16_file(candidate, xml)) {
      xml_path = candidate;
      break;
    }
  }
  if (xml_path.empty()) {
    error = "cannot write task xml";
    return false;
  }
  std::wstring args = L"/create /tn \"";
  args += utf8_to_wide(task_name(schedule_id));
  args += L"\" /xml \"";
  args += xml_path;
  args += L"\" /f";
  std::string output;
  const int code = run_schtasks(args, output, 4096);
  DeleteFileW(xml_path.c_str());
  if (code != 0) {
    error = "schtasks create failed";
    return false;
  }
  return true;
}

void disarm(const std::string& schedule_id) {
  std::wstring args = L"/delete /tn \"";
  args += utf8_to_wide(task_name(schedule_id));
  args += L"\" /f";
  std::string output;
  run_schtasks(args, output, 4096);
}

int cleanup_stale(const std::vector<std::string>& live_ids) {
  std::string listing;
  if (run_schtasks(L"/query /fo CSV /nh", listing, 1024 * 1024) != 0) return 0;
  int removed = 0;
  size_t pos = 0;
  while (pos < listing.size()) {
    const size_t eol = listing.find('\n', pos);
    const std::string line =
        listing.substr(pos, (eol == std::string::npos ? listing.size() : eol) - pos);
    pos = (eol == std::string::npos) ? listing.size() : eol + 1;
    if (line.empty()) continue;
    // CSV 的第一列就是任务名（带引号）。
    const size_t first = line.find('"');
    if (first == std::string::npos) continue;
    const size_t second = line.find('"', first + 1);
    if (second == std::string::npos) continue;
    std::string name = line.substr(first + 1, second - first - 1);
    // 任务名形如 "\dormouse-wake-<id>"。
    while (!name.empty() && (name.front() == '\\' || name.front() == '/')) name.erase(name.begin());
    if (name.rfind(kTaskPrefix, 0) != 0) continue;
    const std::string id = name.substr(std::string(kTaskPrefix).size());
    bool live = false;
    for (const std::string& keep : live_ids) {
      if (keep == id) {
        live = true;
        break;
      }
    }
    if (live) continue;
    disarm(id);
    ++removed;
  }
  return removed;
}

}  // namespace wake_rtc
