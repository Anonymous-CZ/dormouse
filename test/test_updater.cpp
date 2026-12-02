// 单元测试：升级推送纯函数（updater.h）。
// 覆盖版本号解析 / 新旧比较 / 发布清单 JSON 解析 / 相对下载地址拼接。
//
// 只测纯函数：下载、校验、自替换需要真实文件与网络，放在端到端手工验证里，
// 但「解析错了」的后果是静默不升级或误报升级，必须在单测里钉死。
// 编译：cmake ... 后运行 build/test_updater
#include <cstdio>
#include <string>

#include "updater.h"

namespace {

int g_fail = 0;

#define CHECK(cond, name)                       \
  do {                                          \
    if (cond) {                                 \
      std::printf("[PASS] %s\n", name);         \
    } else {                                    \
      std::printf("[FAIL] %s\n", name);         \
      ++g_fail;                                 \
    }                                           \
  } while (0)

// 便捷断言：parse_version 的四个数值段。
bool version_is(const std::string& text, int a, int b, int c, int d) {
  int nums[4] = {-1, -1, -1, -1};
  if (!updater::parse_version(text, nums)) return false;
  return nums[0] == a && nums[1] == b && nums[2] == c && nums[3] == d;
}

// ── 版本号解析 ──

void test_parse_version_accepts() {
  CHECK(version_is("3.3.0", 3, 3, 0, 0), "parse 3.3.0");
  CHECK(version_is("3.3", 3, 3, 0, 0), "parse 3.3 (补齐到四段)");
  CHECK(version_is("3", 3, 0, 0, 0), "parse 3 (单段)");
  CHECK(version_is("3.3.0.1", 3, 3, 0, 1), "parse 3.3.0.1 (四段)");
  CHECK(version_is("v3.3.0", 3, 3, 0, 0), "parse v3.3.0 (v 前缀)");
  CHECK(version_is("V3.3.0", 3, 3, 0, 0), "parse V3.3.0 (大写 V)");
  CHECK(version_is("  3.3.0", 3, 3, 0, 0), "parse 前导空白");
  CHECK(version_is("3.3.0  ", 3, 3, 0, 0), "parse 尾随空白");
  CHECK(version_is("3.3.0-rc1", 3, 3, 0, 0), "parse 预发布后缀 -rc1");
  CHECK(version_is("3.3.0+build7", 3, 3, 0, 0), "parse 构建后缀 +build7");
  // 前导零按数值处理（发布记录是人工录入的，不该因此判为非法而错过更新）
  CHECK(version_is("03.01.0", 3, 1, 0, 0), "parse 03.01.0 (前导零)");
  // 超出四段的尾巴忽略，只比较前四段
  CHECK(version_is("1.2.3.4.5", 1, 2, 3, 4), "parse 1.2.3.4.5 (忽略第五段)");
}

void test_parse_version_rejects() {
  int nums[4] = {0, 0, 0, 0};
  CHECK(!updater::parse_version("", nums), "reject 空串");
  CHECK(!updater::parse_version("v", nums), "reject 只有 v");
  CHECK(!updater::parse_version("latest", nums), "reject latest（非数字）");
  CHECK(!updater::parse_version("3.", nums), "reject 尾点 3.");
  CHECK(!updater::parse_version("3..1", nums), "reject 空段 3..1");
  CHECK(!updater::parse_version(".3.1", nums), "reject 首字符是点");
  CHECK(!updater::parse_version("3.x", nums), "reject 3.x（段落非数字）");
  CHECK(!updater::parse_version("3a.1", nums), "reject 3a.1（数字夹字母）");
  CHECK(!updater::parse_version("3.1 abc", nums), "reject 3.1 abc（夹带内容）");
  CHECK(!updater::parse_version("2026 年 9 月", nums), "reject 日期文案");
  // 数字段超长：不是版本号，且防止后续乘以 10 溢出
  CHECK(!updater::parse_version("999999999999", nums), "reject 超长数字段");
}

// ── 新旧比较 ──

void test_is_newer_version() {
  CHECK(updater::is_newer_version("3.3.0", "3.2.3"), "3.3.0 > 3.2.3");
  CHECK(updater::is_newer_version("3.10.0", "3.9.0"), "3.10.0 > 3.9.0 (按数值非字典序)");
  CHECK(updater::is_newer_version("3.3.0.1", "3.3.0"), "3.3.0.1 > 3.3.0 (第四段生效)");
  CHECK(updater::is_newer_version("v3.3.0", "3.2.3"), "v3.3.0 > 3.2.3 (前缀不影响)");
  CHECK(updater::is_newer_version("4", "3.99.99"), "4 > 3.99.99 (缺位补 0)");

  CHECK(!updater::is_newer_version("3.3.0", "3.3.0"), "同版本不算更新");
  CHECK(!updater::is_newer_version("3.2.3", "3.3.0"), "旧版本不算更新");
  CHECK(!updater::is_newer_version("3.3", "3.3.0"), "3.3 == 3.3.0");
  // 当前版本与候选版本任一解析失败都返回 false：宁可漏提示，不可误提示
  CHECK(!updater::is_newer_version("", "3.3.0"), "候选为空 -> false");
  CHECK(!updater::is_newer_version("3.3.0", ""), "当前为空 -> false");
  CHECK(!updater::is_newer_version("latest", "3.3.0"), "候选非法 -> false");
  CHECK(!updater::is_newer_version("3.3.0", "3.3.0-rc1"),
        "3.3.0 与 3.3.0-rc1 同段 -> false（预发布不视为更新）");
}

// ── 发布清单 JSON ──

void test_parse_release_json_object() {
  const std::string body = R"json({
    "id": 7,
    "version": "3.3.0",
    "changelog": "新增升级推送：启动后自动检查版本，一键升级",
    "download_url": "/downloads/hibernate-ctl.exe",
    "file_size": 710144,
    "published_at": "2026-09-17T08:00:00+00:00"
  })json";
  updater::ReleaseInfo info;
  std::string error;
  CHECK(updater::parse_release_json(body, info, error), "解析对象形态发布记录");
  CHECK(info.version == "3.3.0", "version 提取");
  CHECK(info.notes.find("一键升级") != std::string::npos, "changelog → notes");
  CHECK(info.url == "/downloads/hibernate-ctl.exe", "download_url 提取");
  CHECK(info.size == 710144, "file_size 提取");
  CHECK(info.sha256.empty(), "缺少 sha256 时为空（跳过校验）");
}

void test_parse_release_json_array() {
  // PostgREST 对 RETURNS TABLE 的返回形态依 Accept 头而定，两种都要认。
  const std::string body = R"json([{"version":"3.4.0","download_url":"https://cdn.example.com/h.exe"}])json";
  updater::ReleaseInfo info;
  std::string error;
  CHECK(updater::parse_release_json(body, info, error), "解析数组形态发布记录");
  CHECK(info.version == "3.4.0", "数组形态 version");
  CHECK(info.url == "https://cdn.example.com/h.exe", "数组形态 download_url");
  CHECK(info.size == 0, "缺少 file_size -> 0（体积未知）");

  // 可选字段给字符串而非数字时按「未提供」处理，不能让整条记录解析失败
  const std::string loose = R"json({"version":"3.4.0","download_url":"/x.exe","file_size":"710144"})json";
  updater::ReleaseInfo loose_info;
  error.clear();
  CHECK(updater::parse_release_json(loose, loose_info, error), "file_size 为字符串仍可解析");
  CHECK(loose_info.size == 0, "file_size 非数字 -> 0");

  // sha256 字段当前表里没有，但出现即应被取出（向前兼容）
  const std::string hashed =
      R"json({"version":"3.4.0","download_url":"/x.exe","sha256":"AABBCC"})json";
  updater::ReleaseInfo hash_info;
  error.clear();
  CHECK(updater::parse_release_json(hashed, hash_info, error), "带 sha256 的记录可解析");
  CHECK(hash_info.sha256 == "AABBCC", "sha256 提取（大小写由校验方归一）");
}

void test_parse_release_json_rejects() {
  updater::ReleaseInfo info;
  std::string error;

  error.clear();
  CHECK(!updater::parse_release_json("[]", info, error), "空数组拒绝");
  CHECK(!error.empty(), "空数组有错误摘要");

  error.clear();
  CHECK(!updater::parse_release_json(R"json({"download_url":"/x.exe"})json", info, error),
        "缺 version 拒绝");
  CHECK(!error.empty(), "缺 version 有错误摘要");

  error.clear();
  CHECK(!updater::parse_release_json(R"json({"version":"3.4.0"})json", info, error),
        "缺 download_url 拒绝");

  error.clear();
  CHECK(!updater::parse_release_json(R"json({"version":"","download_url":"/x.exe"})json", info,
                                     error),
        "version 为空串拒绝");

  error.clear();
  CHECK(!updater::parse_release_json("not json at all", info, error), "非法 JSON 拒绝");
  CHECK(!error.empty(), "非法 JSON 有错误摘要");

  error.clear();
  CHECK(!updater::parse_release_json("42", info, error), "标量 JSON 拒绝");
}

// ── 空发布列表（站点停止托管时的「无更新」语义） ──

void test_is_empty_release_list() {
  CHECK(updater::is_empty_release_list("[]"), "裸空数组");
  CHECK(updater::is_empty_release_list("  []  "), "带前后空白的空数组");
  CHECK(updater::is_empty_release_list("\r\n\t[]\n"), "混合空白 + 空数组");
  CHECK(!updater::is_empty_release_list(""), "空串不算空列表（网络/解析错误）");
  CHECK(!updater::is_empty_release_list("  "), "纯空白不算空列表");
  CHECK(!updater::is_empty_release_list("[{\"version\":\"3.4.0\"}]"), "非空数组");
  CHECK(!updater::is_empty_release_list("{\"version\":\"3.4.0\"}"), "对象形态");
  CHECK(!updater::is_empty_release_list("not json"), "非法 JSON");
}

// ── 下载地址拼接 ──

void test_resolve_download_url() {
  const std::string site = "https://updates.example.invalid";
  CHECK(updater::resolve_download_url("/downloads/hibernate-ctl.exe", site) ==
            "https://updates.example.invalid/downloads/hibernate-ctl.exe",
        "相对路径 + 站点 Origin");
  CHECK(updater::resolve_download_url("/a.exe", "https://x.com/") == "https://x.com/a.exe",
        "站点尾部单个斜杠不产生双斜杠");
  CHECK(updater::resolve_download_url("/a.exe", "https://x.com///") == "https://x.com/a.exe",
        "站点尾部多个斜杠不产生多余斜杠");
  CHECK(updater::resolve_download_url("https://cdn.x.com/a.exe", site) ==
            "https://cdn.x.com/a.exe",
        "已是绝对 https 原样返回");
  CHECK(updater::resolve_download_url("https://cdn.x.com/a.exe", "") ==
            "https://cdn.x.com/a.exe",
        "绝对 https 不依赖站点配置");
  // 升级包必须走 https：明文 http 一律拒绝，避免被中间人替换
  CHECK(updater::resolve_download_url("http://x.com/a.exe", site).empty(),
        "http 明文拒绝");
  CHECK(updater::resolve_download_url("/a.exe", "http://x.com").empty(),
        "站点非 https 拒绝");
  CHECK(updater::resolve_download_url("", site).empty(), "空 download_url 拒绝");
  CHECK(updater::resolve_download_url("downloads/a.exe", site).empty(),
        "缺少前导斜杠的相对路径拒绝");
}

}  // namespace

int main() {
  test_parse_version_accepts();
  test_parse_version_rejects();
  test_is_newer_version();
  test_parse_release_json_object();
  test_parse_release_json_array();
  test_parse_release_json_rejects();
  test_is_empty_release_list();
  test_resolve_download_url();
  if (g_fail == 0) {
    std::printf("\n全部升级推送测试通过\n");
    return 0;
  }
  std::printf("\n%d 项升级推送测试失败\n", g_fail);
  return 1;
}
