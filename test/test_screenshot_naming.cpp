// 单元测试：截图文件名模板（gui/screenshot_naming.h）。
// 该头刻意不 include <windows.h>：模板格式化是「用户配置 → 落盘文件名」这条链上唯一
// 可单测的一环（真正的保存要 GDI+，测不了）；而模板是用户手可见的东西，写错一个字母
// 就是「截图存了几百个叫 yyyy-MM-dd 的文件」。
//
// 覆盖点：7 个模板全量、时间各位补零、连续记号识别规则（单字符不替换、超长 run 退化）、
// 扩展名映射、路径拼接的分隔符去重。
#include <cstdio>
#include <string>

#include "gui/screenshot_naming.h"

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

#define CHECK_STR(actual, expected, name)                                     \
  do {                                                                        \
    const std::wstring a_ = (actual);                                         \
    const std::wstring e_ = (expected);                                       \
    if (a_ == e_) {                                                           \
      std::printf("[PASS] %s\n", name);                                       \
    } else {                                                                  \
      std::printf("[FAIL] %s (actual=\"%ls\" expected=\"%ls\")\n", name,      \
                  a_.c_str(), e_.c_str());                                    \
      ++g_fail;                                                               \
    }                                                                         \
  } while (0)

namespace sn = gui::screenshot_naming;

const sn::DateTime kT{2026, 11, 24, 9, 5, 3};

// ───────────────────────── 模板表 ─────────────────────────

void test_templates() {
  CHECK(sn::kTemplateCount == 7, "模板共 7 种（与 sniplite 对齐）");
  CHECK_STR(sn::template_text(0), L"sniplite_yyyy-MM-dd_HH-mm-ss", "模板 0 文案");
  CHECK_STR(sn::template_text(6), L"yyyyMMddHHmmss", "模板 6 文案");

  // 越界下标退模板 0，而不是空串（空模板会生成一个只有扩展名的文件名）。
  CHECK_STR(sn::template_text(-1), L"sniplite_yyyy-MM-dd_HH-mm-ss", "越界下标退默认模板");
  CHECK_STR(sn::template_text(99), L"sniplite_yyyy-MM-dd_HH-mm-ss", "过大下标退默认模板");
}

// ───────────────────────── 格式化 ─────────────────────────

void test_format() {
  CHECK_STR(sn::format(0, kT), L"sniplite_2026-11-24_09-05-03", "模板 0 格式化（补零）");
  CHECK_STR(sn::format(1, kT), L"sniplite_20261124_090503", "模板 1 格式化");
  CHECK_STR(sn::format(2, kT), L"Screenshot_2026-11-24_09-05-03", "模板 2 格式化");
  CHECK_STR(sn::format(4, kT), L"2026-11-24_09-05-03", "模板 4 格式化");
  CHECK_STR(sn::format(6, kT), L"20261124090503", "模板 6 格式化");

  const sn::DateTime midnight{2026, 1, 1, 0, 0, 0};
  CHECK_STR(sn::format(0, midnight), L"sniplite_2026-01-01_00-00-00", "午夜全补零");
}

void test_pattern_rules() {
  // 规则：连续 >= 2 个 y/M/d/H/m/s 才替换；单个字符原样保留。
  CHECK_STR(sn::format_pattern(L"y-M-d", kT), L"y-M-d", "单字符记号不替换（防误伤普通文字）");
  CHECK_STR(sn::format_pattern(L"yy-M-d", kT), L"26-M-d", "两个 y 替换为两位年，单个 M/d 保留");
  CHECK_STR(sn::format_pattern(L"yyyyyy", kT), L"2026", "超长 run 退化为四位年");
  CHECK_STR(sn::format_pattern(L"yyy", kT), L"026", "三位 y 取年后三位");
  CHECK_STR(sn::format_pattern(L"shot_MMdd", kT), L"shot_1124", "中缀模板");
  // 非记号字符原样保留，包括中文与空格（用户可能手改模板文件）。
  CHECK_STR(sn::format_pattern(L"截图 yyyy年MM月dd日", kT), L"截图 2026年11月24日",
            "中文与空格原样保留");
}

// ───────────────────────── 扩展名与路径 ─────────────────────────

void test_extension() {
  CHECK_STR(sn::extension_of(sn::Format::Png), L"png", "PNG 扩展名");
  CHECK_STR(sn::extension_of(sn::Format::Jpg), L"jpg", "JPG 扩展名");
  CHECK_STR(sn::extension_of(sn::Format::Bmp), L"bmp", "BMP 扩展名");
  CHECK(sn::format_index_of("jpg") == static_cast<int>(sn::Format::Jpg), "配置串 jpg → JPG");
  CHECK(sn::format_index_of("jpeg") == static_cast<int>(sn::Format::Jpg), "配置串 jpeg 归一为 JPG");
  CHECK(sn::format_index_of("bmp") == static_cast<int>(sn::Format::Bmp), "配置串 bmp → BMP");
  CHECK(sn::format_index_of("garbage") == static_cast<int>(sn::Format::Png), "未知格式退 PNG");
  CHECK_STR(sn::format_config_value(sn::Format::Jpg), L"jpg", "落盘用的格式串");

  CHECK_STR(sn::with_extension(L"shot", sn::Format::Png), L"shot.png", "拼扩展名");
  CHECK_STR(sn::with_extension(L"shot.png", sn::Format::Png), L"shot.png", "已带同名扩展名不重复拼");
}

void test_join_path() {
  CHECK_STR(sn::join_path(L"C:\\Pictures", L"shot.png"), L"C:\\Pictures\\shot.png", "常规拼接");
  CHECK_STR(sn::join_path(L"C:\\Pictures\\", L"shot.png"), L"C:\\Pictures\\shot.png",
            "目录带尾分隔符不产生双斜杠");
  CHECK_STR(sn::join_path(L"", L"shot.png"), L"shot.png", "空目录只留文件名");

  const std::wstring full = sn::build_file_name(L"D:\\pics", 0, kT, sn::Format::Jpg);
  CHECK_STR(full, L"D:\\pics\\sniplite_2026-11-24_09-05-03.jpg", "目录 + 模板 + 扩展名一条链");
}

}  // namespace

int main() {
  test_templates();
  test_format();
  test_pattern_rules();
  test_extension();
  test_join_path();

  if (g_fail != 0) {
    std::printf("\n%d check(s) FAILED\n", g_fail);
    return 1;
  }
  std::printf("\nall checks passed\n");
  return 0;
}
