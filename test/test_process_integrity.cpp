// 单元测试：进程完整性级别纯逻辑（gui/process_integrity.h）。
//
// 被测的判据只有两条，但它们直接决定用户看到的托盘失败文案是「真因」还是「猜」：
//   ① RID → 级别的映射必须与 Win32 的 S-1-16-xxxx 定义一一对应，不认识的 RID 必须
//      落到 Unknown，而不是被就近归到 Low/Medium（判错会把排查带向错误方向）；
//   ② 「是否被 UIPI 拦在任务栏之外」的唯一判据是**严格低于 Medium**：
//      低/不受信任 = 拦；Medium 及以上 = 放行；Unknown = 不知道就说不知道（不算拦，
//      否则查不到令牌的机器上会弹出一条错误的「你被 UIPI 拦住了」）。
//
// 这里刻意不链接 process_integrity.cpp（它要 windows.h 才能查令牌）：纯逻辑单测的价值
// 就是能在任何环境下跑，Win32 那部分只在真机上由托盘失败路径实测覆盖。
#include <cstdint>
#include <cstdio>
#include <string>

#include "gui/process_integrity.h"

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

using gui::process_integrity::blocks_shell_messaging;
using gui::process_integrity::Level;
using gui::process_integrity::level_from_rid;
using gui::process_integrity::level_name;

void test_rid_mapping() {
  // Win32 官方 RID（sddl.h / winnt.h 的 SECURITY_MANDATORY_*_RID 真值，这里写死字面量，
  // 保证测试不依赖 windows.h；若哪天系统值变了，这条断言会立刻响）。
  CHECK(level_from_rid(0x0000u) == Level::Untrusted, "rid 0x0000 -> untrusted");
  CHECK(level_from_rid(0x1000u) == Level::Low, "rid 0x1000 -> low");
  CHECK(level_from_rid(0x2000u) == Level::Medium, "rid 0x2000 -> medium");
  CHECK(level_from_rid(0x2100u) == Level::MediumPlus, "rid 0x2100 -> medium-plus");
  CHECK(level_from_rid(0x3000u) == Level::High, "rid 0x3000 -> high");
  CHECK(level_from_rid(0x4000u) == Level::System, "rid 0x4000 -> system");

  // 非法 / 中间值一律 Unknown：不允许「就近归类」（0x1100 既不是 Low 也不是 Medium）。
  CHECK(level_from_rid(0x1100u) == Level::Unknown, "rid 0x1100 -> unknown");
  CHECK(level_from_rid(0x2800u) == Level::Unknown, "rid 0x2800 -> unknown");
  CHECK(level_from_rid(0xFFFFu) == Level::Unknown, "rid 0xFFFF -> unknown");
  CHECK(level_from_rid(0xFFFFFFFFu) == Level::Unknown, "rid 0xFFFFFFFF -> unknown");
}

void test_uipi_blocking() {
  // 严格低于 Medium 才会被拦 —— 这是本模块唯一的行为判据。
  CHECK(blocks_shell_messaging(Level::Untrusted), "untrusted is blocked");
  CHECK(blocks_shell_messaging(Level::Low), "low is blocked");

  CHECK(!blocks_shell_messaging(Level::Medium), "medium passes");
  CHECK(!blocks_shell_messaging(Level::MediumPlus), "medium-plus passes");
  CHECK(!blocks_shell_messaging(Level::High), "high passes");
  CHECK(!blocks_shell_messaging(Level::System), "system passes");

  // 查不出来时不下结论：Unknown 不算「被拦」，提示文案才不会冤枉系统。
  CHECK(!blocks_shell_messaging(Level::Unknown), "unknown is not asserted as blocked");
}

void test_level_names() {
  // 名字会进日志与提示文案，必须稳定（改名字等于改用户看到的诊断）。
  CHECK(std::string(level_name(Level::Low)) == "low", "name low");
  CHECK(std::string(level_name(Level::Medium)) == "medium", "name medium");
  CHECK(std::string(level_name(Level::Unknown)) == "unknown", "name unknown");
}

}  // namespace

int main() {
  test_rid_mapping();
  test_uipi_blocking();
  test_level_names();
  if (g_fail == 0) {
    std::printf("all process_integrity tests passed\n");
    return 0;
  }
  std::printf("%d process_integrity test(s) failed\n", g_fail);
  return 1;
}
