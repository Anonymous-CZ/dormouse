// 单元测试：唤醒定时器电源策略的判定纯逻辑（src/wake_policy.h）。
//
// 覆盖点（每一条都对应一次真实的「配了唤醒却醒不了」）：
//   - 中文/英文两种 powercfg 输出都要解析出「交流在前、直流在后」两个索引；输出本地化，
//     一旦改成按字面匹配，换个系统语言就静默失效；
//   - 读不到（空输出 / 只有一个 0x / 没有 0x）必须 ok=false，不得按默认值编造「一切正常」；
//   - **按当前供电方式取值**：本机实测 ac=1、dc=0（插电成功、拔电必失败），只看交流值
//     就会把笔记本最常踩的那种情况报成正常；
//   - 「仅限重要的唤醒计时器」(2) 必须报出来：本程序是普通用户态 waitable timer，
//     不属于「重要」，2 与 0 在用户视角下都是「醒不了」（2026-09 实机复现的根因）；
//   - 修复命令必须**同时**写交流与直流并激活方案 —— 只改一套正是本机踩过的坑；
//   - 唤醒时刻过近的判据边界（休眠落盘要 30~60 秒，闹钟可能已成过去时刻）。
#include <cstdio>
#include <string>

#include "wake_policy.h"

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

using wake_policy::Advice;
using wake_policy::Level;
using wake_policy::Raw;
using wake_policy::Setting;
using wake_policy::Supply;

// 真实机器上的输出（简体中文，RTCWAKE = 交流 2 / 直流 0，即 2026-09 那次「不唤醒」的现场）。
const char* kChineseOutput =
    "\r\n"
    "电源方案 GUID: 6c72dce2-65d6-4d67-b539-4bc1e360c992  (节能)\r\n"
    "  子组 GUID: 238c9fa8-0aad-41ed-83f4-97be242c8f20  (睡眠)\r\n"
    "    GUID 别名: SUB_SLEEP\r\n"
    "    电源设置 GUID: bd3b718a-0680-4d9d-8ab2-e1d2b4ac806d  (允许使用唤醒定时器)\r\n"
    "      GUID 别名: RTCWAKE\r\n"
    "      可能的设置索引: 000\r\n"
    "      可能的设置友好名称: 禁用\r\n"
    "      可能的设置索引: 001\r\n"
    "      可能的设置友好名称: 启用\r\n"
    "      可能的设置索引: 002\r\n"
    "      可能的设置友好名称: 仅限重要的唤醒计算器\r\n"
    "    当前交流电源设置索引: 0x00000002\r\n"
    "    当前直流电源设置索引: 0x00000000\r\n"
    "\r\n";

// 英文系统上的同一份输出（修好之后的取值：交流 1 / 直流 1）。
const char* kEnglishOutput =
    "Power Scheme GUID: 381b4222-f694-41f0-9685-ff5bb260df2e  (Balanced)\n"
    "  Subgroup GUID: 238c9fa8-0aad-41ed-83f4-97be242c8f20  (Sleep)\n"
    "    GUID Alias: SUB_SLEEP\n"
    "    Power Setting GUID: bd3b718a-0680-4d9d-8ab2-e1d2b4ac806d  (Allow wake timers)\n"
    "      GUID Alias: RTCWAKE\n"
    "      Possible Setting Index: 000\n"
    "      Possible Setting Friendly Name: Disable\n"
    "      Possible Setting Index: 001\n"
    "      Possible Setting Friendly Name: Enable\n"
    "      Possible Setting Index: 002\n"
    "      Possible Setting Friendly Name: Important Wake Timers Only\n"
    "    Current AC Power Setting Index: 0x00000001\n"
    "    Current DC Power Setting Index: 0x00000001\n";

Advice eval(const char* out, Supply supply) {
  return wake_policy::evaluate(wake_policy::parse_query(out), supply);
}

// ── 解析 ──

void test_parse_localized() {
  const Raw cn = wake_policy::parse_query(kChineseOutput);
  CHECK(cn.ok, "中文输出解析成功");
  CHECK(cn.ac == Setting::ImportantOnly, "中文输出：交流索引 2（仅限重要）");
  CHECK(cn.dc == Setting::Disabled, "中文输出：直流索引 0（禁用）");

  const Raw en = wake_policy::parse_query(kEnglishOutput);
  CHECK(en.ok, "英文输出解析成功（不按字面匹配，换语言不失效）");
  CHECK(en.ac == Setting::Enabled, "英文输出：交流索引 1");
  CHECK(en.dc == Setting::Enabled, "英文输出：直流索引 1");
}

void test_parse_failures() {
  CHECK(!wake_policy::parse_query("").ok, "空输出不编造结论");
  CHECK(!wake_policy::parse_query("你没有执行此操作所需的权限。\n").ok, "报错输出不编造结论");
  // 只有「可能的设置索引」(十进制) 与 GUID：没有 0x 值 → 必须判为没读到。
  CHECK(!wake_policy::parse_query(
             "电源设置 GUID: bd3b718a-0680-4d9d-8ab2-e1d2b4ac806d\n"
             "  可能的设置索引: 000\n")
             .ok,
        "只有十进制/ GUID 时判为没读到");
  CHECK(!wake_policy::parse_query("  当前交流电源设置索引: 0x00000001\n").ok,
        "只有一个 0x 值判为没读到（交流/直流缺一不可）");
}

void test_parse_edge_cases() {
  // "0x" 后面没有数字时不能原地打转，后面两个有效值仍要取到。
  const Raw r = wake_policy::parse_query("0xZZ\nAC: 0x00000001\nDC: 0x00000000\n");
  CHECK(r.ok && r.ac == Setting::Enabled && r.dc == Setting::Disabled,
        "跳过伪造的 0x 前缀后仍能取到两个索引");

  // 取值不认识（既不是 0/1/2）：解析成功但判定保持未知，不得当成正常。
  const Raw weird = wake_policy::parse_query("AC: 0x00000007\nDC: 0x00000007\n");
  CHECK(weird.ok, "无法识别的取值仍算解析成功");
  CHECK(weird.ac == Setting::Unknown, "无法识别的取值映射为 Unknown");
  const Advice a = wake_policy::evaluate(weird, Supply::Ac);
  CHECK(a.level == Level::Unknown, "无法识别的取值不判成正常");
  CHECK(!a.needs_fix, "无法识别的取值不建议改策略（先让用户自查）");
}

void test_supply_mapping() {
  CHECK(wake_policy::supply_from_ac_line_status(1) == Supply::Ac, "ACLineStatus=1 为交流");
  CHECK(wake_policy::supply_from_ac_line_status(0) == Supply::Dc, "ACLineStatus=0 为电池");
  CHECK(wake_policy::supply_from_ac_line_status(255) == Supply::Unknown,
        "ACLineStatus=255 为未知");
}

// ── 判定 ──

void test_battery_is_the_laptop_trap() {
  // 本机真实状态：交流已改成 1，直流还是 0。插电正常、拔电必失败。
  const Advice on_ac = eval(kChineseOutput, Supply::Ac);
  CHECK(on_ac.level == Level::WarnImportantOnly, "交流=2 报「仅限重要」（本次不唤醒的根因）");
  CHECK(on_ac.needs_fix, "「仅限重要」建议修复");
  CHECK(on_ac.effective == Setting::ImportantOnly, "生效值 = 交流那套");

  const Advice on_battery = eval(kChineseOutput, Supply::Dc);
  CHECK(on_battery.level == Level::DangerDisabled, "同一方案在电池上=0，必须报禁用");
  CHECK(on_battery.needs_fix, "电池下禁用同样建议修复");
  CHECK(on_battery.effective == Setting::Disabled, "生效值 = 直流那套");
}

void test_enabled_is_ok() {
  const Advice a = eval(kEnglishOutput, Supply::Ac);
  CHECK(a.level == Level::Ok, "交流=1 判定正常");
  CHECK(!a.needs_fix, "正常时不建议改策略");
  CHECK(a.effective == Setting::Enabled, "生效值 = 1");
  CHECK(std::string(wake_policy::copy_command(a)) == wake_policy::kVerifyCommand,
        "正常时复制的是验证命令");

  const Advice dc = eval(kEnglishOutput, Supply::Dc);
  CHECK(dc.level == Level::Ok, "直流=1 在电池上同样正常");
}

void test_unknown_supply_falls_back_to_ac() {
  const Raw r = wake_policy::parse_query(kEnglishOutput);  // 交流 1 / 直流 1
  const Advice a = wake_policy::evaluate(r, Supply::Unknown);
  CHECK(a.level == Level::Ok, "供电方式未知时按交流值判定");
  CHECK(a.supply == Supply::Unknown, "结论里保留「供电方式未知」这一事实");
}

void test_unreadable_is_unknown_not_ok() {
  const Advice a = wake_policy::evaluate(Raw{}, Supply::Ac);
  CHECK(a.level == Level::Unknown, "没读到判为未知，不是正常");
  CHECK(!a.needs_fix, "没读到不说「去改策略」");
  CHECK(std::string(wake_policy::copy_command(a)) == wake_policy::kQueryCommand,
        "没读到给的是查询命令");
}

// 每档都必须有完整文案：空文案会画出一条空白 InfoBar（看不出来是 bug，只像没加载）。
// **默认构造的那份也要检查**：UiState::wake_policy 的初值就是它，进入页面到探测结果回来
// 之间的展示态，以及后台执行器未启动（--screenshot）时长期停留的就是这一份。
void test_texts_are_present() {
  const Advice items[] = {Advice{}, eval(kEnglishOutput, Supply::Ac), eval(kChineseOutput, Supply::Ac),
                          eval(kChineseOutput, Supply::Dc), wake_policy::evaluate(Raw{}, Supply::Ac)};
  bool all_present = true;
  for (const auto& a : items) {
    if (a.title[0] == '\0' || a.desc[0] == '\0' || a.button[0] == '\0') all_present = false;
  }
  const Advice fresh;
  CHECK(all_present, "五档结论（含默认构造）的标题/说明/按钮文案都非空");
  CHECK(fresh.level == Level::Unknown && !fresh.needs_fix, "默认构造是「未读取」且不建议改策略");
  CHECK(std::string(wake_policy::copy_command(fresh)) == wake_policy::kQueryCommand,
        "默认构造复制的是查询命令");
}

// ── 修复命令 ──

void test_fix_command_covers_both_supplies() {
  const std::string fix = wake_policy::kFixCommand;
  CHECK(fix.find("setacvalueindex") != std::string::npos, "修复命令包含交流侧写入");
  CHECK(fix.find("setdcvalueindex") != std::string::npos,
        "修复命令必须同时写直流侧（只改一套正是本机踩过的坑）");
  CHECK(fix.find("setactive") != std::string::npos, "修复命令包含方案重新激活");
  CHECK(fix.find(" RTCWAKE 1") != std::string::npos, "修复目标是 RTCWAKE 且写 1（启用）");
  CHECK(std::string(wake_policy::copy_command(eval(kChineseOutput, Supply::Dc))) == fix,
        "需要修复时复制的是修复命令");
  CHECK(std::string(wake_policy::kQueryCommand).find("RTCWAKE") != std::string::npos,
        "查询命令查的是 RTCWAKE 这一项");
  // 验证命令只能证明「注册成功」，不能证明「会唤醒」——文案这一点不能丢。
  CHECK(std::string(wake_policy::kVerifyCommand) == "powercfg /waketimers",
        "验证命令是 powercfg /waketimers");
}

// ── 唤醒时刻过近 ──

void test_too_close_to_suspend() {
  CHECK(wake_policy::kMinLeadMs == 2 * 60 * 1000, "提前量阈值是 2 分钟");
  const int64_t now = 1000000;
  CHECK(!wake_policy::too_close_to_suspend(now + wake_policy::kMinLeadMs, now),
        "正好 2 分钟不提示");
  CHECK(wake_policy::too_close_to_suspend(now + wake_policy::kMinLeadMs - 1, now),
        "差 1 毫秒就提示");
  CHECK(wake_policy::too_close_to_suspend(now + 25000, now), "25 秒后唤醒（本机实测场景）要提示");
  CHECK(wake_policy::too_close_to_suspend(now, now), "同一时刻要提示");
  CHECK(!wake_policy::too_close_to_suspend(now + 8 * 3600000, now), "8 小时后唤醒不提示");
}

}  // namespace

int main() {
  test_parse_localized();
  test_parse_failures();
  test_parse_edge_cases();
  test_supply_mapping();
  test_battery_is_the_laptop_trap();
  test_enabled_is_ok();
  test_unknown_supply_falls_back_to_ac();
  test_unreadable_is_unknown_not_ok();
  test_texts_are_present();
  test_fix_command_covers_both_supplies();
  test_too_close_to_suspend();
  if (g_fail == 0) {
    std::printf("\n全部唤醒定时器电源策略测试通过\n");
    return 0;
  }
  std::printf("\n%d 项唤醒定时器电源策略测试失败\n", g_fail);
  return 1;
}
