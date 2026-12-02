// 截图文件名模板（3.23.0）。
//
// 与 hotkey_math.h / screenshot_math.h 同一约定：**刻意不 include <windows.h>**。
// 这里出现的 DateTime 是本头自带的（字段与 SYSTEMTIME 同序同名），由调用方从
// GetLocalTime() 拷过来；测试直接用字面量构造，不必依赖系统时钟。
//
// 规则照搬 sniplite 的 name_format（config.c:124-145）：
//   · **连续两个及以上**的 y / M / d / H / m / s 才替换成时间字段；
//   · 单个字符原样保留 —— 这条不是洁癖：用户手改模板写「shot_y-M-d_大图」时，
//     单个 y/M/d 通常是普通文字，无差别替换会把文件名替换成谁也看不懂的样子；
//   · y 的位数取 run 长度（2 → 两位年、3 → 年后三位、>=4 → 四位年）；
//     M/d/H/m/s 一律两位补零（三位及以上的 run 按两位处理，不引入「月份缩写」这类
//     受语言影响的输出 —— 文件名不该随系统语言变化）。
#pragma once

#include <cstddef>
#include <string>

namespace gui::screenshot_naming {

// 与 SYSTEMTIME 同序同名（调用方逐个字段拷，不做 memcpy —— 两者布局没有保证）。
struct DateTime {
  int year = 1970;
  int month = 1;
  int day = 1;
  int hour = 0;
  int minute = 0;
  int second = 0;
};

enum class Format { Png = 0, Jpg = 1, Bmp = 2 };

inline constexpr int kFormatCount = 3;

// ───────────────────────── 模板表 ─────────────────────────

inline constexpr int kTemplateCount = 7;

// 7 个模板与 sniplite 逐字一致（用户换工具时文件名习惯不必重学）。
inline const wchar_t* template_text(int index) {
  static const wchar_t* kTemplates[kTemplateCount] = {
      L"sniplite_yyyy-MM-dd_HH-mm-ss",
      L"sniplite_yyyyMMdd_HHmmss",
      L"Screenshot_yyyy-MM-dd_HH-mm-ss",
      L"Screenshot_yyyyMMdd_HHmmss",
      L"yyyy-MM-dd_HH-mm-ss",
      L"yyyyMMdd_HHmmss",
      L"yyyyMMddHHmmss",
  };
  if (index < 0 || index >= kTemplateCount) return kTemplates[0];
  return kTemplates[index];
}

// ───────────────────────── 格式化 ─────────────────────────

inline int pow10(int digits) {
  int v = 1;
  for (int i = 0; i < digits; ++i) v *= 10;
  return v;
}

inline std::wstring pad_number(int value, int digits) {
  if (digits <= 0) digits = 1;
  const int mod = pow10(digits);
  int v = value % mod;
  if (v < 0) v = 0;
  std::wstring out(digits, L'0');
  for (int i = digits - 1; i >= 0; --i) {
    out[static_cast<std::size_t>(i)] = static_cast<wchar_t>(L'0' + (v % 10));
    v /= 10;
  }
  return out;
}

inline bool is_time_token(wchar_t c) {
  return c == L'y' || c == L'M' || c == L'd' || c == L'H' || c == L'm' || c == L's';
}

// 记号 → 数值。注意 M（月）与 m（分）大小写不同，d（日）与 D 无关。
inline int time_token_value(wchar_t c, const DateTime& t) {
  switch (c) {
    case L'y':
      return t.year;
    case L'M':
      return t.month;
    case L'd':
      return t.day;
    case L'H':
      return t.hour;
    case L'm':
      return t.minute;
    case L's':
      return t.second;
    default:
      return 0;
  }
}

// 按规则展开一个模板串。导出给测试与「预览文件名」共用（不要在页面里另写一遍）。
inline std::wstring format_pattern(const wchar_t* pattern, const DateTime& t) {
  std::wstring out;
  if (pattern == nullptr) return out;
  const std::wstring s(pattern);
  std::size_t i = 0;
  while (i < s.size()) {
    const wchar_t c = s[i];
    if (!is_time_token(c)) {
      out.push_back(c);
      ++i;
      continue;
    }
    std::size_t run = 1;
    while (i + run < s.size() && s[i + run] == c) ++run;
    if (run < 2) {
      // 单个记号：原样保留（见文件头「这条不是洁癖」）。
      out.push_back(c);
      i += run;
      continue;
    }
    int digits = static_cast<int>(run);
    // 年最多四位；其余字段最多两位。超出的 run 长度按上限处理，不产生「月份缩写」。
    const int cap = (c == L'y') ? 4 : 2;
    if (digits > cap) digits = cap;
    if (c == L'y') {
      out += pad_number(time_token_value(c, t), digits);
    } else {
      // 非年份统一两位补零：一位的 run 已在上面的 run<2 分支里保留原样，
      // 所以这里 digits 恒为 2，显式写出来是为了让「MM」与「MMM」输出一致。
      out += pad_number(time_token_value(c, t), 2);
    }
    i += run;
  }
  return out;
}

inline std::wstring format(int index, const DateTime& t) {
  return format_pattern(template_text(index), t);
}

// ───────────────────────── 格式 / 扩展名 ─────────────────────────

inline std::wstring extension_of(Format f) {
  switch (f) {
    case Format::Jpg:
      return L"jpg";
    case Format::Bmp:
      return L"bmp";
    case Format::Png:
    default:
      return L"png";
  }
}

// 落盘用的配置串（小写、无点）。与 format_index_of 互逆。
inline std::wstring format_config_value(Format f) { return extension_of(f); }

// 配置串 → 格式下标（越界/无法识别退 PNG：截图存 PNG 是最不丢信息的默认）。
inline int format_index_of(const std::string& key) {
  if (key == "jpg" || key == "jpeg" || key == "JPG" || key == "JPEG") {
    return static_cast<int>(Format::Jpg);
  }
  if (key == "bmp" || key == "BMP") return static_cast<int>(Format::Bmp);
  return static_cast<int>(Format::Png);
}

inline Format format_at(int index) {
  switch (index) {
    case static_cast<int>(Format::Jpg):
      return Format::Jpg;
    case static_cast<int>(Format::Bmp):
      return Format::Bmp;
    default:
      return Format::Png;
  }
}

inline const wchar_t* format_label(int index) {
  switch (format_at(index)) {
    case Format::Jpg:
      return L"JPG";
    case Format::Bmp:
      return L"BMP";
    case Format::Png:
    default:
      return L"PNG";
  }
}

inline bool ends_with_ci(const std::wstring& s, const std::wstring& suffix) {
  if (s.size() < suffix.size()) return false;
  const std::size_t off = s.size() - suffix.size();
  for (std::size_t i = 0; i < suffix.size(); ++i) {
    wchar_t a = s[off + i];
    wchar_t b = suffix[i];
    if (a >= L'A' && a <= L'Z') a = static_cast<wchar_t>(a - L'A' + L'a');
    if (b >= L'A' && b <= L'Z') b = static_cast<wchar_t>(b - L'A' + L'a');
    if (a != b) return false;
  }
  return true;
}

// 补扩展名。已经有同名扩展名时不重复拼（用户手改过的目录里可能已带）。
inline std::wstring with_extension(const std::wstring& name, Format f) {
  const std::wstring ext = L"." + extension_of(f);
  if (ends_with_ci(name, ext)) return name;
  return name + ext;
}

// ───────────────────────── 路径 ─────────────────────────

// 目录 + 文件名。目录尾部分隔符去重（手填 %USERPROFILE%\Pictures\ 很常见），
// 空目录退化为「只给文件名」（保存到当前目录由调用方决定，这里不猜）。
inline std::wstring join_path(const std::wstring& dir, const std::wstring& name) {
  if (dir.empty()) return name;
  const wchar_t last = dir.back();
  if (last == L'\\' || last == L'/') return dir + name;
  return dir + L"\\" + name;
}

// 完整落盘路径：目录 + 模板展开 + 扩展名。
inline std::wstring build_file_name(const std::wstring& dir, int template_index,
                                    const DateTime& t, Format f) {
  return join_path(dir, with_extension(format(template_index, t), f));
}

}  // namespace gui::screenshot_naming
