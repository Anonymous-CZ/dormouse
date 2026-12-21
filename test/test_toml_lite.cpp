// 单元测试：配置用 TOML 编解码（toml_lite.h）。
// 覆盖「写出去能读回来」的往返、Windows 路径/中文的转义、以及必须报错的畸形输入。
//
// 为什么值得单测：配置文件是全程序状态的唯一持久化载体，编解码错一处的后果不是崩
// 而是「用户设置静默丢失 / 软件计划被清空」，这类问题在 GUI 里极难复现。
// 编译：cmake 配置后运行 build/test_toml_lite
#include <cstdio>
#include <string>

#include "nlohmann/json.hpp"
#include "toml_lite.h"

namespace {

int g_fail = 0;

#define CHECK(cond, name)                          \
  do {                                             \
    if (cond) {                                    \
      std::printf("[PASS] %s\n", name);            \
    } else {                                       \
      std::printf("[FAIL] %s\n", name);            \
      ++g_fail;                                    \
    }                                              \
  } while (0)

using nlohmann::json;

// 往返：dump 后 parse，返回是否还原成同一棵树。
bool round_trip(const json& source, json& back, std::string& error) {
  std::string text;
  if (!toml_lite::dump(source, text, &error)) return false;
  if (!toml_lite::parse(text, back, &error)) return false;
  return true;
}

void test_round_trip_settings() {
  // 与真实 config.toml 同构：标量 + 嵌套表 + 表数组（软件控制节点）。
  // 软件 profile / 计划单独构造后塞进数组：嵌套初始化列表写到第三层以后基本无法靠肉眼数括号。
  const json profile1 = {{"id", "p1"},
                         {"name", "记事本"},
                         {"enabled", true},
                         {"executablePath", "C:\\Windows\\System32\\notepad.exe"},
                         {"arguments", "--new-window"},
                         {"workingDirectory", "C:\\Users\\测试 用户\\Documents"},
                         {"elevate", false},
                         {"processName", "notepad"},
                         {"windowTitle", "无标题 - 记事本"},
                         {"forceTerminateAfterClose", true},
                         {"gracefulCloseTimeoutSec", 30},
                         {"closeBeforeHibernate", true},
                         {"closeBeforeSleep", false},
                         {"configRevision", int64_t{1726531200000}}};
  const json profile2 = {{"id", "p2"},
                         {"name", "Steam"},
                         {"enabled", false},
                         {"executablePath", "D:\\Steam\\steam.exe"},
                         {"arguments", ""},
                         {"workingDirectory", "D:\\Steam"},
                         {"elevate", true},
                         {"processName", "steam"},
                         {"windowTitle", ""},
                         {"forceTerminateAfterClose", false},
                         {"gracefulCloseTimeoutSec", 10},
                         {"closeBeforeHibernate", false},
                         {"closeBeforeSleep", false},
                         {"configRevision", int64_t{0}}};
  const json schedule1 = {{"id", "s1"},
                          {"programId", "p1"},
                          {"operation", "stop"},
                          {"trigger", "weekly"},
                          {"onceAtMs", int64_t{0}},
                          {"localTime", "23:30"},
                          {"weekdays", 62},
                          {"enabled", true},
                          {"nextRunAtMs", int64_t{1726587000000}},
                          {"lastRunAtMs", int64_t{0}},
                          {"lastResult", "ok"},
                          {"label", "工作日收工"}};
  const json source = {
      {"autostart", false},
      {"minimizeToTray", true},
      {"remindSec", 60},
      {"themeMode", "dark"},
      {"lastNotifiedUpdate", "3.5.0"},
      {"programControl",
       {{"version", 2},
        {"profiles", json::array({profile1, profile2})},
        {"schedules", json::array({schedule1})},
        {"launches", json::array()}}}};

  json back;
  std::string error;
  CHECK(round_trip(source, back, error), "往返：dump -> parse 成功");
  CHECK(back == source, "往返：树完全一致（含中文/反斜杠路径/大整数/表数组）");

  std::string text;
  std::string dump_error;
  CHECK(toml_lite::dump(source, text, &dump_error), "dump 成功");
  CHECK(text.find("[[programControl.profiles]]") != std::string::npos,
        "dump：对象数组写成 [[表数组]]");
  CHECK(text.find("[programControl]") != std::string::npos, "dump：嵌套对象写成 [表]");
  CHECK(text.find("C:\\\\Windows\\\\System32\\\\notepad.exe") != std::string::npos,
        "dump：反斜杠被转义（否则读回会变成非法转义序列）");
  CHECK(text.find("记事本") != std::string::npos, "dump：UTF-8 中文原样保留");
  CHECK(text.find("launches = []") != std::string::npos, "dump：空数组写成 []（TOML 无法表达空表数组）");
}

void test_scalar_types() {
  json source = {{"b_true", true},
                 {"b_false", false},
                 {"i_zero", 0},
                 {"i_negative", -17},
                 {"i_big", int64_t{9223372036854775807LL}},
                 {"u_big", uint64_t{18446744073709551615ULL}},
                 {"f", 1.5},
                 {"f_whole", 3.0},
                 {"s_empty", ""},
                 {"s_escape", std::string("tab\there\nnewline\"quote\\slash")},
                 {"s_quote", std::string("a\"b")},
                 {"arr_ints", json::array({1, 2, 3})},
                 {"arr_strings", json::array({"x", "y"})},
                 {"arr_empty", json::array()},
                 {"arr_bool", json::array({true, false})}};

  json back;
  std::string error;
  CHECK(round_trip(source, back, error), "标量：往返成功");
  CHECK(back == source, "标量：bool/整数/浮点/转义字符串/数组全部一致");

  std::string text;
  toml_lite::dump(source, text, &error);
  CHECK(text.find("f_whole = 3.0") != std::string::npos,
        "标量：整数值浮点补 .0（否则读回变成整数）");
  CHECK(text.find("tab\\there\\nnewline") != std::string::npos, "标量：控制字符转义");
}

void test_null_and_unsupported() {
  json with_null = {{"a", 1}, {"b", nullptr}};
  std::string text;
  std::string error;
  CHECK(toml_lite::dump(with_null, text, &error), "null：dump 不失败（TOML 无 null，跳过）");
  CHECK(text.find("b") == std::string::npos, "null：被跳过而不是写坏文件");

  json mixed = {{"bad", json::array({1, json::object({{"k", 1}})})}};
  CHECK(!toml_lite::dump(mixed, text, &error), "异构数组：dump 报错而不是丢数据");
  CHECK(!error.empty(), "异构数组：给出错误原因");

  json top_array = json::array({1, 2});
  CHECK(!toml_lite::dump(top_array, text, &error), "顶层不是表：dump 报错");
}

void test_parse_hand_written() {
  // 用户手改后的形态：注释、空行、CRLF、引号键、字面字符串、下划线整数、十六进制、
  // 内联表、跨行数组、点号键。
  const std::string text =
      "# dormouse configuration\r\n"
      "\r\n"
      "autostart = true   # 开机自启\r\n"
      "remindSec = 1_200\r\n"
      "mask = 0x7F\r\n"
      "\"weird key\" = 'literal \\n not escaped'\r\n"
      "inline = { a = 1, b = \"two\" }\r\n"
      "list = [\r\n"
      "  1,\r\n"
      "  2,   # 数组内注释\r\n"
      "  3,\r\n"
      "]\r\n"
      "when = 2026-09-17T10:00:00Z\r\n"
      "[programControl]\r\n"
      "version = 2\r\n"
      "[[programControl.profiles]]\r\n"
      "id = \"p1\"\r\n"
      "elevate = false\r\n"
      "[[programControl.profiles]]\r\n"
      "id = \"p2\"\r\n"
      "elevate = true\r\n"
      "[programControl.extra]\r\n"
      "note = \"子表跟在表数组之后仍解析到正确的父节点\"\r\n";

  json parsed;
  std::string error;
  CHECK(toml_lite::parse(text, parsed, &error), "解析：手写形态（注释/CRLF/引号键/跨行数组）");
  if (!error.empty()) std::printf("       error: %s\n", error.c_str());

  CHECK(parsed.value("autostart", false) == true, "解析：bool + 行尾注释");
  CHECK(parsed.value("remindSec", 0) == 1200, "解析：下划线分隔整数");
  CHECK(parsed.value("mask", 0) == 127, "解析：十六进制整数");
  CHECK(parsed.value("weird key", std::string()) == std::string("literal \\n not escaped"),
        "解析：引号键 + 字面字符串不处理转义");
  CHECK(parsed["inline"].value("a", 0) == 1 && parsed["inline"].value("b", std::string()) == "two",
        "解析：内联表");
  CHECK(parsed["list"] == json::array({1, 2, 3}), "解析：跨行数组 + 数组内注释");
  CHECK(parsed["when"] == "2026-09-17T10:00:00Z", "解析：日期时间按字符串保留（本子集不解释）");
  CHECK(parsed["programControl"].value("version", 0) == 2, "解析：嵌套表");
  CHECK(parsed["programControl"]["profiles"].size() == 2, "解析：连续表数组");
  CHECK(parsed["programControl"]["profiles"][1].value("id", std::string()) == "p2",
        "解析：表数组元素顺序");
  CHECK(parsed["programControl"]["extra"].value("note", std::string()).size() > 0,
        "解析：表数组之后的子表挂回父节点");
}

void test_parse_unicode_escapes() {
  const std::string text =
      "s = \"\\u4e2d\\u6587 \\U0001F600 \\\"q\\\" \\\\ \\t\"\r\n"
      "path = \"C:\\\\Program Files\\\\app.exe\"\r\n";
  json parsed;
  std::string error;
  CHECK(toml_lite::parse(text, parsed, &error), "解析：unicode 转义");
  CHECK(parsed.value("s", std::string()) == std::string("中文 \xF0\x9F\x98\x80 \"q\" \\ \t"),
        "解析：\\uXXXX / \\UXXXXXXXX / 转义引号与反斜杠");
  CHECK(parsed.value("path", std::string()) == std::string("C:\\Program Files\\app.exe"),
        "解析：Windows 路径反斜杠还原");
}

void test_parse_rejects() {
  json parsed;
  std::string error;

  error.clear();
  CHECK(!toml_lite::parse("[unterminated\r\n", parsed, &error), "拒绝：表头未闭合");
  CHECK(!error.empty(), "拒绝：表头错误带行号");

  error.clear();
  CHECK(!toml_lite::parse("key value\r\n", parsed, &error), "拒绝：缺少 '='");

  error.clear();
  CHECK(!toml_lite::parse("key = \"unterminated\r\n", parsed, &error), "拒绝：字符串未闭合");

  error.clear();
  CHECK(!toml_lite::parse("key = \"\"\"multi\"\"\"\r\n", parsed, &error),
        "拒绝：多行字符串（本子集不支持，必须报错而不是当成空串）");

  error.clear();
  CHECK(!toml_lite::parse("key = [1, 2\r\n", parsed, &error), "拒绝：数组未闭合");

  error.clear();
  CHECK(!toml_lite::parse("key = 1 trailing\r\n", parsed, &error), "拒绝：值后有多余字符");

  error.clear();
  CHECK(!toml_lite::parse("key = \"a\\qb\"\r\n", parsed, &error), "拒绝：非法转义序列");
}

void test_parse_empty_and_whitespace() {
  json parsed = {{"stale", 1}};
  std::string error;
  CHECK(toml_lite::parse("", parsed, &error), "解析：空文件");
  CHECK(parsed == json::object(), "解析：空文件得到空对象");

  parsed = json::object();
  CHECK(toml_lite::parse("\r\n# only a comment\r\n\r\n", parsed, &error), "解析：只有注释");
  CHECK(parsed == json::object(), "解析：只有注释得到空对象");

  parsed = json::object();
  CHECK(toml_lite::parse("a = 1", parsed, &error), "解析：末行无换行");
  CHECK(parsed.value("a", 0) == 1, "解析：末行无换行的值");
}

void test_nested_table_in_table_array() {
  // 表数组元素里的子表：`[a.b.c]` 必须挂到最后一个 [[a.b]] 元素上（TOML 规范语义）。
  json source = {{"a", {{"b", json::array({{{"c", {{"d", 1}}}}})}}}};
  json back;
  std::string error;
  CHECK(round_trip(source, back, error), "深度嵌套：往返成功");
  CHECK(back == source, "深度嵌套：表数组元素内的子表结构一致");
}

void test_pipeline_round_trip() {
  // 多条流水线的节点表数组和触发器子表必须各自挂回正确的流水线。
  const auto source = json::parse(R"({"programControl":{"version":2,"profiles":[],"pipelines":[
    {"id":"a","enabled":true,"trigger":{"type":"manual"},"nodes":[{"id":"a1","value":1000},{"id":"a2","value":50}]},
    {"id":"b","enabled":false,"trigger":{"type":"process_start","programId":"p1"},"nodes":[{"id":"b1","value":1}]}
  ]}})");
  json back;
  std::string error;
  CHECK(round_trip(source, back, error), "流水线：嵌套表数组往返成功");
  CHECK(back == source, "流水线：两个节点列表、触发器和顺序完全保留");
}

}  // namespace

int main() {
  test_round_trip_settings();
  test_scalar_types();
  test_null_and_unsupported();
  test_parse_hand_written();
  test_parse_unicode_escapes();
  test_parse_rejects();
  test_parse_empty_and_whitespace();
  test_nested_table_in_table_array();
  test_pipeline_round_trip();

  if (g_fail == 0) {
    std::printf("\nall toml_lite tests passed\n");
    return 0;
  }
  std::printf("\n%d check(s) failed\n", g_fail);
  return 1;
}
