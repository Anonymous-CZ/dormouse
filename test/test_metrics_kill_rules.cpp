// 单元测试：结束进程的安全判据（src/metrics_math.h 的 KillTarget / evaluate_kill）。
//
// 为什么这份单测最重要：本功能是**不可逆**的 —— 判错一次就是误杀别人的进程，
// 甚至误杀系统关键进程。而且判据本身只在「名字、路径、能不能打开」这几个字符串上做文章，
// 写错了不会有任何编译期或运行期报错，只会安静地放行。因此每一条规则都单独钉一个用例。
//
// 另外这里刻意回归两件从截图里**看不出来**的事：
//   1) 「打不开」必须排在「名字不符」之前 —— 否则每一个以更高权限运行的进程都会显示
//      「PID 可能已被复用」，用户会去排查一个根本不存在的问题（实机截图暴露过这条）；
//   2) 路径判定必须按**目录段**而不是子串 —— 否则 C:\Windows\System32Backup\x.exe
//      会被当成系统目录。
#include <cstdio>
#include <string>

#include "metrics_math.h"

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

using namespace metrics_math;

void test_ascii_equal_ci() {
  CHECK(ascii_equal_ci("chrome.exe", "chrome.exe"), "完全相同");
  CHECK(ascii_equal_ci("Chrome.EXE", "chrome.exe"), "大小写不敏感");
  CHECK(!ascii_equal_ci("chrome.exe", "chrome2.exe"), "内容不同");
  CHECK(!ascii_equal_ci("chrome.exe", "notchrome.exe"), "长度不同（必须等值而非子串）");
  CHECK(!ascii_equal_ci("", "chrome.exe"), "空串与有值不等");
  CHECK(ascii_equal_ci("", ""), "两个空串相等");
}

void test_protected_names() {
  // 结束这些会直接蓝屏 / 桌面消失 / 无法登录，一条都不能漏。
  CHECK(is_protected_process_name("csrss.exe"), "csrss 受保护");
  CHECK(is_protected_process_name("CSRSS.EXE"), "受保护名单大小写不敏感");
  CHECK(is_protected_process_name("lsass.exe"), "lsass 受保护");
  CHECK(is_protected_process_name("winlogon.exe"), "winlogon 受保护");
  CHECK(is_protected_process_name("dwm.exe"), "dwm 受保护（桌面合成器）");
  CHECK(is_protected_process_name("services.exe"), "services 受保护");
  CHECK(is_protected_process_name("System"), "System（无 .exe 后缀）受保护");
  CHECK(is_protected_process_name("Registry"), "Registry 受保护");
  CHECK(is_protected_process_name("Memory Compression"), "Memory Compression 受保护");
  CHECK(is_protected_process_name("MsMpEng.exe"), "Defender 引擎受保护");
  // explorer 一并保护：远程杀掉它只会让用户桌面消失（系统会自己重启它），收益为零。
  CHECK(is_protected_process_name("explorer.exe"), "explorer 受保护");

  // 普通程序不能被误伤，否则这个功能就没用了。
  CHECK(!is_protected_process_name("chrome.exe"), "chrome 不受保护");
  CHECK(!is_protected_process_name("notepad.exe"), "notepad 不受保护");
  CHECK(!is_protected_process_name(""), "空名字不当成受保护（交给名字比对那条拒绝）");
  CHECK(!is_protected_process_name("csrss"), "只有 'csrss'（无后缀）不在名单里，按普通进程处理");
}

void test_protected_paths() {
  CHECK(is_protected_path("C:\\Windows\\System32\\svchost.exe"), "System32 受保护");
  CHECK(is_protected_path("c:\\windows\\system32\\SVCHOST.EXE"), "路径大小写不敏感");
  CHECK(is_protected_path("C:/Windows/System32/svchost.exe"), "正斜杠同样识别");
  CHECK(is_protected_path("C:\\Windows\\SysWOW64\\foo.exe"), "SysWOW64 受保护");
  CHECK(is_protected_path("C:\\Windows\\WinSxS\\foo.exe"), "WinSxS 受保护");

  // 按目录段判定：同前缀的其它目录不能误判（子串判定会把它们一起拒掉）。
  CHECK(!is_protected_path("C:\\Windows\\System32Backup\\x.exe"), "System32Backup 不是系统目录");
  CHECK(!is_protected_path("D:\\Windows\\System32Tools\\x.exe"), "System32Tools 不是系统目录");
  CHECK(!is_protected_path("C:\\Program Files\\App\\app.exe"), "普通程序目录不受保护");
  CHECK(!is_protected_path(""), "空路径不受保护（调用方会跳过这项判定）");
}

KillTarget target(const char* name, const char* path) {
  KillTarget t;
  t.pid = 1234;
  t.name = name;
  t.path = path;
  return t;
}

void test_evaluate_kill_allow() {
  const auto decision = evaluate_kill(target("chrome.exe", "C:\\Program Files\\Google\\chrome.exe"));
  CHECK(decision.allowed, "普通程序允许结束");
  CHECK(std::string(decision.reason).empty(), "允许时不给理由");

  // 路径拿不到（空）时跳过路径判定，但其余判据照常 —— 不能因为「查不到路径」就整体放行。
  CHECK(evaluate_kill(target("chrome.exe", "")).allowed, "路径为空时其余判据照常通过");
  CHECK(!evaluate_kill(target("lsass.exe", "")).allowed, "路径为空不影响名字黑名单生效");
}

void test_evaluate_kill_pid_guard() {
  KillTarget sys = target("System", "");
  sys.pid = 4;
  CHECK(!evaluate_kill(sys).allowed, "PID 4 拒绝");
  CHECK(std::string(evaluate_kill(sys).reason) == "系统关键进程（PID 0 / 4），禁止结束",
        "PID 4 的理由文案");

  KillTarget idle = target("chrome.exe", "");
  idle.pid = 0;
  CHECK(!evaluate_kill(idle).allowed, "PID 0 拒绝（哪怕名字像个普通程序）");
}

void test_evaluate_kill_self() {
  KillTarget self = target("hibernate-ctl.exe", "");
  self.is_self = true;
  CHECK(!evaluate_kill(self).allowed, "拒绝结束自身");
  CHECK(std::string(evaluate_kill(self).reason) == "不能结束 hibernate-ctl 自身", "自身拒绝的理由文案");
}

void test_evaluate_kill_order() {
  // 「打不开」优先于「名字不符」：打不开时名字根本读不出来，name_matches 必然为 false，
  // 若先判名字不符，界面会对每一个提权进程说「PID 可能已被复用」—— 原因说错了比没原因更糟。
  KillTarget unreadable = target("lsaiso.exe", "");
  unreadable.openable_medium = false;
  unreadable.name_matches = false;  // 读不到名字时调用方必须这么传
  const auto decision = evaluate_kill(unreadable);
  CHECK(!decision.allowed, "打不开的进程拒绝");
  CHECK(std::string(decision.reason) == "受保护进程（以更高权限运行），已拒绝",
        "打不开时给「受保护进程」而不是「PID 已复用」");

  // 能打开但名字对不上 → PID 复用，拒绝。
  KillTarget reused = target("chrome.exe", "C:\\Program Files\\Google\\chrome.exe");
  reused.name_matches = false;
  CHECK(!evaluate_kill(reused).allowed, "名字不符拒绝");
  CHECK(std::string(evaluate_kill(reused).reason) == "进程名与预期不符（PID 可能已被复用），已拒绝",
        "名字不符的理由文案");
}

void test_evaluate_kill_blacklists() {
  KillTarget protected_name = target("csrss.exe", "C:\\Windows\\System32\\csrss.exe");
  CHECK(!evaluate_kill(protected_name).allowed, "系统关键进程名拒绝");

  // 名字不在名单里、但可执行文件在系统目录下 → 仍然拒绝（名单不可能穷尽）。
  KillTarget in_system32 = target("weirdhelper.exe", "C:\\Windows\\System32\\weirdhelper.exe");
  CHECK(!evaluate_kill(in_system32).allowed, "系统目录下的程序拒绝");
  CHECK(std::string(evaluate_kill(in_system32).reason) == "系统目录下的程序，禁止结束",
        "系统目录拒绝的理由文案");
}

}  // namespace

int main() {
  test_ascii_equal_ci();
  test_protected_names();
  test_protected_paths();
  test_evaluate_kill_allow();
  test_evaluate_kill_pid_guard();
  test_evaluate_kill_self();
  test_evaluate_kill_order();
  test_evaluate_kill_blacklists();

  if (g_fail == 0) {
    std::printf("\n[test_metrics_kill_rules] ALL PASS\n");
    return 0;
  }
  std::printf("\n[test_metrics_kill_rules] %d FAILED\n", g_fail);
  return 1;
}
