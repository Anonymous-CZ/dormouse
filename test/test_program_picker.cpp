// 单元测试：软件选择后的字段派生纯规则（gui/program_picker_rules.h）。
// 该头刻意不 include <windows.h>、不依赖 COM / 文件系统，因此本测试可独立链接运行。
// 覆盖点：路径取文件名 / 父目录、去扩展名（多后缀、无扩展名、前导点、中文）、
//        名称回退链（描述 → 产品名 → 文件名）、空白与超长描述的裁剪（不切断 UTF-8）。
#include <cstdio>
#include <string>

#include "gui/program_picker_rules.h"

namespace {

int g_fail = 0;

#define CHECK(cond, name)                                                     \
  do {                                                                        \
    if (cond) {                                                               \
      std::printf("[PASS] %s\n", name);                                       \
    } else {                                                                  \
      std::printf("[FAIL] %s\n", name);                                       \
      ++g_fail;                                                               \
    }                                                                         \
  } while (0)

#define CHECK_EQ(actual, expected, name)                                      \
  do {                                                                        \
    const std::string a_ = (actual);                                          \
    const std::string e_ = (expected);                                        \
    if (a_ == e_) {                                                           \
      std::printf("[PASS] %s\n", name);                                       \
    } else {                                                                  \
      std::printf("[FAIL] %s (actual=\"%s\" expected=\"%s\")\n", name,         \
                  a_.c_str(), e_.c_str());                                    \
      ++g_fail;                                                               \
    }                                                                         \
  } while (0)

using gui::program_picker_rules::derive_name;
using gui::program_picker_rules::derive_process_name;
using gui::program_picker_rules::derive_working_directory;
using gui::program_picker_rules::exe_stem;
using gui::program_picker_rules::file_name;
using gui::program_picker_rules::kMaxNameBytes;

// UTF-8 校验：截断只允许发生在字符边界上（续字节 0x80..0xBF 不得作为首字节出现）。
bool is_valid_utf8(const std::string& text) {
  size_t i = 0;
  while (i < text.size()) {
    const unsigned char lead = static_cast<unsigned char>(text[i]);
    size_t extra = 0;
    if (lead < 0x80) {
      extra = 0;
    } else if ((lead & 0xE0) == 0xC0) {
      extra = 1;
    } else if ((lead & 0xF0) == 0xE0) {
      extra = 2;
    } else if ((lead & 0xF8) == 0xF0) {
      extra = 3;
    } else {
      return false;  // 续字节当首字节 / 非法前导字节
    }
    if (i + extra >= text.size()) return false;
    for (size_t k = 1; k <= extra; ++k) {
      if ((static_cast<unsigned char>(text[i + k]) & 0xC0) != 0x80) return false;
    }
    i += extra + 1;
  }
  return true;
}

// 路径 → 文件名：反斜杠与正斜杠都要认，且不能被 UTF-8 字节干扰。
void test_file_name() {
  CHECK_EQ(file_name("C:\\Program Files\\Google\\Chrome\\Application\\chrome.exe"),
           "chrome.exe", "file_name 反斜杠路径");
  CHECK_EQ(file_name("C:/tools/app.exe"), "app.exe", "file_name 正斜杠路径");
  CHECK_EQ(file_name("app.exe"), "app.exe", "file_name 无目录部分");
  CHECK_EQ(file_name("C:\\目录\\微信.exe"), "微信.exe", "file_name 中文路径");
  CHECK_EQ(file_name("C:\\dir\\"), "", "file_name 尾部分隔符（目录形态无文件名）");
  CHECK_EQ(file_name(""), "", "file_name 空串");
}

// 去扩展名：只去掉最后一段扩展名；前导点文件名不当扩展名处理。
void test_exe_stem() {
  CHECK_EQ(exe_stem("chrome.exe"), "chrome", "stem 去掉 .exe");
  CHECK_EQ(exe_stem("CHROME.EXE"), "CHROME", "stem 大写扩展名同样去掉");
  CHECK_EQ(exe_stem("app.tar.gz"), "app.tar", "stem 多后缀只去最后一段");
  CHECK_EQ(exe_stem("noext"), "noext", "stem 无扩展名原样");
  CHECK_EQ(exe_stem(".gitconfig"), ".gitconfig", "stem 前导点不算扩展名");
  CHECK_EQ(exe_stem("含 空格.exe"), "含 空格", "stem 保留空格与中文");
  CHECK_EQ(exe_stem(""), "", "stem 空串");
}

// 名称回退链：描述 →（空白视为空）产品名 → 文件名去扩展名。
void test_derive_name() {
  CHECK_EQ(derive_name("Google Chrome", "Chrome", "chrome.exe"), "Google Chrome",
           "name 优先用描述");
  CHECK_EQ(derive_name("   ", "Google Chrome", "chrome.exe"), "Google Chrome",
           "name 描述为空白时回退产品名");
  CHECK_EQ(derive_name("", "", "chrome.exe"), "chrome", "name 两者皆空回退文件名");
  CHECK_EQ(derive_name("  Chrome  ", "", "chrome.exe"), "Chrome",
           "name 描述首尾空白被裁剪");
  CHECK_EQ(derive_name("", "  产品名  ", "app.exe"), "产品名",
           "name 产品名同样裁剪空白");
  CHECK_EQ(derive_name("微信", "", "WeChat.exe"), "微信", "name 中文描述保留");
}

// 超长描述必须裁剪到校验允许的长度（program_store 的 kMaxNameLength 是 120 字节），
// 且不得把多字节字符截成半个。
void test_derive_name_truncation() {
  const std::string ascii(300, 'A');
  const std::string ascii_name = derive_name(ascii, "", "app.exe");
  CHECK(ascii_name.size() <= kMaxNameBytes, "name 超长 ASCII 描述被裁剪");
  CHECK(ascii_name == std::string(kMaxNameBytes, 'A'), "name 裁剪后保留前 kMaxNameBytes 字节");

  // 40 个「中」= 120 字节，再加长就会越界；验证不会切出半个字符。
  std::string cjk;
  for (int i = 0; i < 60; ++i) cjk += "中";
  const std::string cjk_name = derive_name(cjk, "", "app.exe");
  CHECK(cjk_name.size() <= kMaxNameBytes, "name 超长中文描述被裁剪");
  CHECK(is_valid_utf8(cjk_name), "name 裁剪落在 UTF-8 字符边界上");
  CHECK(cjk_name.size() % 3 == 0, "name 中文裁剪后仍是整字符（3 字节/字）");
}

// 进程名恒取 exe 文件名（不参与回退链，也不能变成产品名）。
void test_derive_process_name() {
  CHECK_EQ(derive_process_name("chrome.exe"), "chrome.exe", "process 原样保留扩展名");
  CHECK_EQ(derive_process_name("WeChat.exe"), "WeChat.exe", "process 大小写原样");
  CHECK_EQ(derive_process_name("noext"), "noext", "process 无扩展名原样");
  CHECK_EQ(derive_process_name(""), "", "process 空串");
}

// 工作目录 = exe 所在文件夹；无目录部分时留空（交由用户手填）。
void test_derive_working_directory() {
  CHECK_EQ(derive_working_directory("C:\\a\\b\\app.exe"), "C:\\a\\b",
           "workdir 反斜杠父目录");
  CHECK_EQ(derive_working_directory("C:/a/b/app.exe"), "C:/a/b",
           "workdir 正斜杠父目录");
  CHECK_EQ(derive_working_directory("C:\\app.exe"), "C:", "workdir 盘根下的文件");
  CHECK_EQ(derive_working_directory("app.exe"), "", "workdir 无目录部分留空");
  CHECK_EQ(derive_working_directory("C:\\a\\b\\"), "C:\\a\\b",
           "workdir 尾部反斜杠不产出多余分隔符");
  CHECK_EQ(derive_working_directory(""), "", "workdir 空串");
}

}  // namespace

int main() {
  test_file_name();
  test_exe_stem();
  test_derive_name();
  test_derive_name_truncation();
  test_derive_process_name();
  test_derive_working_directory();
  if (g_fail == 0) {
    std::printf("\n全部软件选择字段派生测试通过\n");
    return 0;
  }
  std::printf("\n%d 项软件选择字段派生测试失败\n", g_fail);
  return 1;
}
