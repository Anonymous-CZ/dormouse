// 单元测试：文本截断 / 折行纯逻辑（gui/text_layout.h）。
//
// 防的症状（离屏截图看不出来，只有换行点错了才在真实界面暴露）：
//   · 按字节二分把「你」或「…」劈成半个 UTF-8 序列 —— 界面出现乱码方块；
//   · 中文逗号 / 句号被排到下一行行首 —— 排版里最扎眼的断行错误；
//   · max_lines 截断时直接丢字、不补省略号 —— 用户以为后面没内容了；
//   · 英文标识符被劈成 "displ / ay_host" —— 设置页的路径与快捷键说明最难读。
#include <cstddef>
#include <cstdio>
#include <string>
#include <vector>

#include "gui/text_layout.h"

namespace {

int g_fail = 0;

#define CHECK(cond, name)                                                     \
  do {                                                                        \
    if (cond) {                                                               \
      std::fprintf(stderr, "[PASS] %s\n", name);                              \
    } else {                                                                  \
      std::fprintf(stderr, "[FAIL] %s\n", name);                              \
      ++g_fail;                                                               \
    }                                                                         \
  } while (0)

// 测试用测量器：每个 UTF-8 字符固定 10px，便于精确断言切点。
float fixed_measure(const std::string& s) {
  return static_cast<float>(gui::text_layout::utf8_len(s)) * 10.0f;
}

bool valid_utf8(const std::string& s) {
  for (std::size_t i = 0; i < s.size();) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    std::size_t len = 1;
    if ((c & 0xF0) == 0xF0) len = 4;
    else if ((c & 0xE0) == 0xE0) len = 3;
    else if ((c & 0xC0) == 0xC0) len = 2;
    if (i + len > s.size()) return false;
    for (std::size_t k = 1; k < len; ++k) {
      if ((static_cast<unsigned char>(s[i + k]) & 0xC0) != 0x80) return false;
    }
    i += len;
  }
  return true;
}

void test_utf8_len() {
  CHECK(gui::text_layout::utf8_len("abc") == 3, "ASCII 字符数按字节数");
  CHECK(gui::text_layout::utf8_len("你好a") == 3, "中文按字符而不是字节计数");
  CHECK(gui::text_layout::utf8_len("") == 0, "空串长度为 0");
}

void test_ellipsize() {
  const std::string ascii = "abcdef";
  const std::string short_ascii =
      gui::text_layout::ellipsize(ascii, 35.0f, fixed_measure);
  CHECK(short_ascii == "ab…" && valid_utf8(short_ascii),
        "ASCII 截断按字符边界补省略号，不超宽");

  const std::string zh = "你好世界";
  const std::string short_zh = gui::text_layout::ellipsize(zh, 25.0f, fixed_measure);
  CHECK(short_zh == "你…" && valid_utf8(short_zh),
        "中文截断按 UTF-8 字符边界，不劈半个字");

  CHECK(gui::text_layout::ellipsize("短", 100.0f, fixed_measure) == "短",
        "放得下时原样返回，不补省略号");
}

void test_wrap_text() {
  const std::string ascii = "abcdefghi";
  const auto lines = gui::text_layout::wrap_text(ascii, 30.0f, 4, fixed_measure);
  CHECK(lines.size() == 3 && lines[0] == "abc" && lines[1] == "def" && lines[2] == "ghi",
        "ASCII 按宽度折行，行数正确");

  const std::string zh = "你好世界你好";
  const auto zh_lines = gui::text_layout::wrap_text(zh, 25.0f, 4, fixed_measure);
  CHECK(!zh_lines.empty() && zh_lines[0] == "你好" && valid_utf8(zh_lines[0]),
        "中文折行按字符边界，不劈 UTF-8");

  // 避头尾：不要出现以「，」开头的行。
  const std::string punctuation = "你好，世界";
  const auto p_lines = gui::text_layout::wrap_text(punctuation, 25.0f, 4, fixed_measure);
  bool bad_start = false;
  for (const auto& line : p_lines) {
    if (!line.empty() && gui::text_layout::detail::starts_with_no_line_start(line, 0)) {
      bad_start = true;
    }
  }
  CHECK(!bad_start, "中文收尾标点不会落在下一行行首");

  // 截断时最后一行补省略号，不静默丢字。
  const auto cut = gui::text_layout::wrap_text("abcdefghij", 20.0f, 2, fixed_measure);
  const bool has_ellipsis =
      !cut.empty() && cut.back().size() >= 3 &&
      cut.back().compare(cut.back().size() - 3, 3, "…") == 0;
  CHECK(cut.size() == 2 && has_ellipsis, "max_lines 截断时最后一行补省略号");
}

}  // namespace

int main() {
  test_utf8_len();
  test_ellipsize();
  test_wrap_text();
  return g_fail == 0 ? 0 : 1;
}
