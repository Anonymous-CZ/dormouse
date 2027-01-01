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

// ── GitHub 发布记录 JSON ──
//
// 这些断言防的是「静默升级错东西」：升级是下载文件改名自替换，挑错资产、或把一个
// draft / 预发布版本当成正式版推给用户，用户侧只会看到「升级成功」，直到远控行为
// 变了才有人发现。因此资产必须精确匹配、draft/prerelease 必须拒绝。

const char* const kAsset = "dormouse-paired.exe";

void test_parse_github_release_basic() {
  const std::string body = R"json({
    "tag_name": "v3.28.0",
    "draft": false,
    "prerelease": false,
    "body": "远控恢复电源与计划七条",
    "assets": [
      {"name": "dormouse.exe", "size": 1937408,
       "browser_download_url": "https://github.com/o/r/releases/download/v3.28.0/dormouse.exe"},
      {"name": "dormouse-paired.exe", "size": 2023936,
       "digest": "sha256:d5fefcbe4c3bffb221c60d0e42cf310e246d00c06c11e6f5a09205ff6bc2bf78",
       "browser_download_url": "https://github.com/o/r/releases/download/v3.28.0/dormouse-paired.exe"}
    ]
  })json";
  updater::ReleaseInfo info;
  std::string error;
  CHECK(updater::parse_github_release(body, kAsset, info, error), "解析 GitHub 发布记录");
  CHECK(info.version == "v3.28.0", "tag_name → version（保留 v 前缀，由比较方容忍）");
  CHECK(info.notes.find("电源与计划") != std::string::npos, "body → notes");
  CHECK(info.url == "https://github.com/o/r/releases/download/v3.28.0/dormouse-paired.exe",
        "精确挑中 paired 资产（而不是同 Release 里的离线 EXE）");
  CHECK(info.size == 2023936, "资产 size → 期望体积");
  CHECK(info.sha256 == "d5fefcbe4c3bffb221c60d0e42cf310e246d00c06c11e6f5a09205ff6bc2bf78",
        "digest 去掉 sha256: 前缀 → 期望哈希");
}

void test_parse_github_release_optional_fields() {
  // 没有 digest / body / size 时不得整条解析失败：体积未知则跳过体积校验，哈希空则跳过。
  const std::string body = R"json({
    "tag_name": "v3.29.0",
    "assets": [{"name": "dormouse-paired.exe",
                "browser_download_url": "https://example.invalid/dormouse-paired.exe"}]
  })json";
  updater::ReleaseInfo info;
  std::string error;
  CHECK(updater::parse_github_release(body, kAsset, info, error), "缺可选字段仍可解析");
  CHECK(info.size == 0, "缺 size -> 0（体积未知）");
  CHECK(info.sha256.empty(), "缺 digest -> 空（跳过哈希校验）");
  CHECK(info.notes.empty(), "缺 body -> 空 notes");

  // digest 是别的算法时必须忽略：拿非 sha256 的值去和本地 sha256 比会恒定 mismatch。
  const std::string other = R"json({
    "tag_name": "v3.29.0",
    "assets": [{"name": "dormouse-paired.exe", "digest": "sha512:abcd",
                "browser_download_url": "https://example.invalid/dormouse-paired.exe"}]
  })json";
  updater::ReleaseInfo other_info;
  error.clear();
  CHECK(updater::parse_github_release(other, kAsset, other_info, error), "非 sha256 digest 仍可解析");
  CHECK(other_info.sha256.empty(), "非 sha256 digest 被忽略（不参与校验）");
}

void test_parse_github_release_rejects() {
  updater::ReleaseInfo info;
  std::string error;

  // 资产名不存在：宁可失败，也不能退化成「挑一个 EXE」——那会把用户换成另一个变体。
  error.clear();
  CHECK(!updater::parse_github_release(
            R"json({"tag_name":"v3.28.0","assets":[{"name":"dormouse.exe","browser_download_url":"https://x.invalid/a.exe"}]})json",
            kAsset, info, error),
        "找不到目标资产拒绝");
  CHECK(!error.empty(), "找不到资产有错误摘要");

  // 只有 zip 资产（历史版本如此）：必须拒绝，否则升级会下载 zip 去自替换，直接自毁。
  error.clear();
  CHECK(!updater::parse_github_release(
            R"json({"tag_name":"v3.28.0","assets":[{"name":"dormouse-3.28.0-windows-x64-paired.zip","browser_download_url":"https://x.invalid/a.zip"}]})json",
            kAsset, info, error),
        "只有 zip 资产时拒绝");

  // draft / prerelease：/releases/latest 理论上不返回，但发布后被改回 draft 时要挡住。
  error.clear();
  CHECK(!updater::parse_github_release(
            R"json({"tag_name":"v3.28.0","draft":true,"assets":[{"name":"dormouse-paired.exe","browser_download_url":"https://x.invalid/a.exe"}]})json",
            kAsset, info, error),
        "draft 拒绝");
  error.clear();
  CHECK(!updater::parse_github_release(
            R"json({"tag_name":"v3.28.0","prerelease":true,"assets":[{"name":"dormouse-paired.exe","browser_download_url":"https://x.invalid/a.exe"}]})json",
            kAsset, info, error),
        "prerelease 拒绝");

  error.clear();
  CHECK(!updater::parse_github_release(R"json({"assets":[]})json", kAsset, info, error),
        "缺 tag_name 拒绝");
  CHECK(!error.empty(), "缺 tag_name 有错误摘要");

  error.clear();
  CHECK(!updater::parse_github_release(R"json({"tag_name":"","assets":[]})json", kAsset, info,
                                      error),
        "tag_name 为空串拒绝");

  // 资产没有 browser_download_url：没有可下载的地址，不能编一个。
  error.clear();
  CHECK(!updater::parse_github_release(
            R"json({"tag_name":"v3.28.0","assets":[{"name":"dormouse-paired.exe"}]})json",
            kAsset, info, error),
        "资产缺 browser_download_url 拒绝");

  // 资产名必须精确匹配：旧名 hibernate-ctl-paired.exe 不得被当成目标资产。
  error.clear();
  CHECK(!updater::parse_github_release(
            R"json({"tag_name":"v3.25.2","assets":[{"name":"hibernate-ctl-paired.exe","browser_download_url":"https://x.invalid/a.exe"}]})json",
            kAsset, info, error),
        "旧资产名不算目标资产（不做模糊匹配）");

  error.clear();
  CHECK(!updater::parse_github_release("not json at all", kAsset, info, error),
        "非法 JSON 拒绝");
  CHECK(!error.empty(), "非法 JSON 有错误摘要");

  error.clear();
  CHECK(!updater::parse_github_release("[]", kAsset, info, error), "数组形态拒绝");
  CHECK(!updater::parse_github_release("42", kAsset, info, error), "标量 JSON 拒绝");

  // 资产名未配置：一律拒绝，绝不「挑第一个 EXE」。
  error.clear();
  CHECK(!updater::parse_github_release(R"json({"tag_name":"v3.28.0"})json", "", info, error),
        "资产名为空拒绝");
}

// ── 下载地址拼接 ──

void test_resolve_download_url() {
  const std::string site = "https://updates.example.invalid";
  CHECK(updater::resolve_download_url("/downloads/dormouse.exe", site) ==
            "https://updates.example.invalid/downloads/dormouse.exe",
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

// ── 发布记录缓存的记账规则 ──
//
// 防的症状：ETag 前进得比记录快（200 的响应解析失败时）。那样下一次请求会拿到 304，
// 客户端沿用**旧记录**冒充「云端最新」—— 跨版本升级就会拿旧版本的体积去核对新版本
// 的文件，表现为「下载的是最新版的，匹配的版本却不对」。

void test_cache_etag_advances_with_record() {
  updater::ReleaseCache cache;
  updater::ReleaseInfo record;
  record.version = "v3.37.0";
  record.size = 2149376;

  CHECK(updater::absorb_response(cache, false, "E1", &record) == updater::CacheOutcome::UseFresh,
        "200 且解析成功 -> 用新记录");
  CHECK(cache.etag == "E1", "解析成功后 ETag 才前进");
  CHECK(cache.has_record && cache.record.version == "v3.37.0", "缓存里是新记录");

  CHECK(updater::absorb_response(cache, true, "", nullptr) == updater::CacheOutcome::UseCached,
        "304 -> 沿用缓存里的记录");
  CHECK(cache.etag == "E1", "304 时 ETag 不动");
  CHECK(cache.record.version == "v3.37.0", "304 时记录不被覆盖");

  // 解析失败：ETag 与记录都不许前进 —— 否则下一次 304 会把旧记录当成「云端最新」。
  CHECK(updater::absorb_response(cache, false, "E2", nullptr) == updater::CacheOutcome::Rejected,
        "200 但解析失败 -> 拒绝");
  CHECK(cache.etag == "E1", "解析失败时 ETag 不前进");
  CHECK(cache.record.version == "v3.37.0", "解析失败时记录不被覆盖");

  // 304 但压根没有缓存记录：必须拒绝，不能拿空记录当「云端最新」。
  updater::ReleaseCache empty;
  CHECK(updater::absorb_response(empty, true, "", nullptr) == updater::CacheOutcome::Rejected,
        "304 但没有缓存记录 -> 拒绝");
}

// ── 期望值与实际下载物的版本对齐 ──
//
// 防的症状：拿 A 版本的体积去核对 B 版本的文件。体积 / 哈希只有和文件实际出自的
// 那条发布记录配套才有意义，否则跨版本升级必然卡在「安装包体积不符」。

void test_align_versions() {
  using updater::VersionAlign;
  CHECK(updater::align_versions("v3.37.0", "3.37.0") == VersionAlign::Match, "版本一致");
  CHECK(updater::align_versions("3.37.0", "3.37.0.0") == VersionAlign::Match,
        "四段版本与三段视为一致");
  CHECK(updater::align_versions("v3.37.0", "3.38.0") == VersionAlign::Newer,
        "文件比记录新（同名资产被新版本覆盖）");
  CHECK(updater::align_versions("v3.37.0", "3.37.1") == VersionAlign::Newer, "补丁号更大也算新");
  CHECK(updater::align_versions("v3.37.0", "3.36.0") == VersionAlign::Older,
        "文件比记录旧（产物被旧版本覆盖）");
  CHECK(updater::align_versions("v3.37.0", "") == VersionAlign::Unknown, "文件版本读不出来");
  CHECK(updater::align_versions("", "3.37.0") == VersionAlign::Unknown, "记录没有版本");
  CHECK(updater::align_versions("latest", "3.37.0") == VersionAlign::Unknown, "非法版本号");
}

// ── 发布记录缓存的落盘序列化 ──
//
// 防的症状：ETag 缓存只存在内存里 → 每次重启首查都是一次全新 200，白耗 GitHub 匿名
// 配额（60/小时/IP）。落盘后重启首查带 If-None-Match 命中 304 免费。这里钉死「写得出去、
// 读得回来」，以及「坏记录必须被拒绝，不能冒充云端最新」。

void test_cache_serialization() {
  updater::ReleaseCache cache;
  cache.has_record = true;
  cache.etag = "W/\"abc123\"";
  cache.record.version = "v3.43.1";
  cache.record.notes = "更新说明";
  cache.record.url = "https://github.com/o/r/releases/download/v3.43.1/dormouse-paired.exe";
  cache.record.size = 2023936;
  cache.record.sha256 = "d5fefcbe4c3bffb221c60d0e42cf310e246d00c06c11e6f5a09205ff6bc2bf78";

  const std::string text = updater::serialize_cache(cache);
  CHECK(!text.empty(), "有记录 -> 序列化非空");

  updater::ReleaseCache back;
  CHECK(updater::deserialize_cache(text, back), "序列化后可反序列化");
  CHECK(back.has_record, "反序列化后 has_record 为真");
  CHECK(back.etag == "W/\"abc123\"", "ETag 原样往返（含引号）");
  CHECK(back.record.version == "v3.43.1", "版本往返");
  CHECK(back.record.url == cache.record.url, "直链往返");
  CHECK(back.record.size == 2023936, "体积往返");
  CHECK(back.record.sha256 == cache.record.sha256, "哈希往返");
  CHECK(back.record.notes == "更新说明", "说明往返");

  // 空缓存（没有记录）不落盘：返回空串，读取侧拿到空串返回 false。
  updater::ReleaseCache empty_cache;
  CHECK(updater::serialize_cache(empty_cache).empty(), "无记录 -> 序列化空串");
  updater::ReleaseCache tmp;
  CHECK(!updater::deserialize_cache("", tmp), "空串反序列化返回 false");

  // 损坏 / 不自洽的记录必须拒绝，宁可重新拉一次也不能冒充云端最新。
  CHECK(!updater::deserialize_cache("not json at all", tmp), "非法 JSON 拒绝");
  CHECK(!updater::deserialize_cache("[]", tmp), "数组形态拒绝");
  CHECK(!updater::deserialize_cache(R"json({"etag":"x"})json", tmp), "缺 record 拒绝");
  CHECK(!updater::deserialize_cache(
            R"json({"record":{"version":"","url":"https://x.invalid/a.exe"}})json", tmp),
        "版本为空拒绝");
  CHECK(!updater::deserialize_cache(
            R"json({"record":{"version":"3.43.1","url":"http://x.invalid/a.exe"}})json", tmp),
        "直链非 https 拒绝");
}

}  // namespace

int main() {
  test_parse_version_accepts();
  test_parse_version_rejects();
  test_is_newer_version();
  test_parse_github_release_basic();
  test_parse_github_release_optional_fields();
  test_parse_github_release_rejects();
  test_resolve_download_url();
  test_cache_etag_advances_with_record();
  test_align_versions();
  test_cache_serialization();
  if (g_fail == 0) {
    std::printf("\n全部升级推送测试通过\n");
    return 0;
  }
  std::printf("\n%d 项升级推送测试失败\n", g_fail);
  return 1;
}
