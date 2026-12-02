// 极简 TOML 编解码实现（子集说明见 toml_lite.h）。
#include "toml_lite.h"

#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <vector>

namespace toml_lite {
namespace {

using nlohmann::json;

// ────────────────────────────── 序列化 ──────────────────────────────

bool is_scalar(const json& v) {
  return v.is_boolean() || v.is_number() || v.is_string();
}

enum class Kind { Null, Scalar, ScalarArray, EmptyArray, Object, TableArray, Unsupported };

Kind classify(const json& v) {
  if (v.is_null()) return Kind::Null;
  if (is_scalar(v)) return Kind::Scalar;
  if (v.is_object()) return Kind::Object;
  if (!v.is_array()) return Kind::Unsupported;
  if (v.empty()) return Kind::EmptyArray;
  bool all_scalar = true;
  bool all_object = true;
  for (const json& item : v) {
    all_scalar = all_scalar && is_scalar(item);
    all_object = all_object && item.is_object();
  }
  if (all_scalar) return Kind::ScalarArray;
  if (all_object) return Kind::TableArray;
  return Kind::Unsupported;
}

bool is_bare_key(const std::string& key) {
  if (key.empty()) return false;
  for (const char c : key) {
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') || c == '_' || c == '-';
    if (!ok) return false;
  }
  return true;
}

// 基本字符串转义：只有 TOML 保留字符和 C0 控制字符需要处理，UTF-8 原样输出。
std::string quote_string(const std::string& s) {
  std::string out;
  out.reserve(s.size() + 2);
  out.push_back('"');
  for (const char ch : s) {
    const unsigned char c = static_cast<unsigned char>(ch);
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\b': out += "\\b"; break;
      case '\t': out += "\\t"; break;
      case '\n': out += "\\n"; break;
      case '\f': out += "\\f"; break;
      case '\r': out += "\\r"; break;
      default:
        if (c < 0x20 || c == 0x7F) {
          char buf[8] = {0};
          std::snprintf(buf, sizeof(buf), "\\u%04X", static_cast<unsigned>(c));
          out += buf;
        } else {
          out.push_back(ch);
        }
        break;
    }
  }
  out.push_back('"');
  return out;
}

std::string format_key(const std::string& key) {
  return is_bare_key(key) ? key : quote_string(key);
}

std::string join_path(const std::vector<std::string>& path) {
  std::string out;
  for (size_t i = 0; i < path.size(); ++i) {
    if (i != 0) out.push_back('.');
    out += format_key(path[i]);
  }
  return out;
}

// 标量字面量。整数/浮点走 nlohmann 的 dump（最短往返表示），特殊浮点单独处理。
std::string format_scalar(const json& v) {
  if (v.is_string()) return quote_string(v.get<std::string>());
  if (v.is_boolean()) return v.get<bool>() ? "true" : "false";
  if (v.is_number_unsigned()) return std::to_string(v.get<uint64_t>());
  if (v.is_number_integer()) return std::to_string(v.get<int64_t>());
  const double d = v.get<double>();
  if (std::isnan(d)) return "nan";
  if (std::isinf(d)) return d > 0 ? "inf" : "-inf";
  std::string s = v.dump();
  if (s.find('.') == std::string::npos && s.find('e') == std::string::npos &&
      s.find('E') == std::string::npos) {
    s += ".0";  // 整数形态的浮点会被读回成整数，补小数点保持类型
  }
  return s;
}

std::string format_inline_array(const json& arr) {
  std::string out = "[";
  for (size_t i = 0; i < arr.size(); ++i) {
    if (i != 0) out += ", ";
    out += format_scalar(arr[i]);
  }
  out += "]";
  return out;
}

// 写一个表的「直属」内容：先全部标量，再子表 / 表数组（TOML 要求标量先于子表头）。
bool dump_table_body(const json& obj, const std::vector<std::string>& path, std::string& out,
                     std::string& error);

bool dump_children(const json& obj, const std::vector<std::string>& path, std::string& out,
                   std::string& error) {
  for (auto it = obj.begin(); it != obj.end(); ++it) {
    const Kind kind = classify(it.value());
    if (kind != Kind::Object && kind != Kind::TableArray) continue;
    std::vector<std::string> child = path;
    child.push_back(it.key());
    if (kind == Kind::Object) {
      out += "\n[" + join_path(child) + "]\n";
      if (!dump_table_body(it.value(), child, out, error)) return false;
      continue;
    }
    for (const json& element : it.value()) {
      out += "\n[[" + join_path(child) + "]]\n";
      if (!dump_table_body(element, child, out, error)) return false;
    }
  }
  return true;
}

bool dump_table_body(const json& obj, const std::vector<std::string>& path, std::string& out,
                     std::string& error) {
  for (auto it = obj.begin(); it != obj.end(); ++it) {
    const json& v = it.value();
    const Kind kind = classify(v);
    switch (kind) {
      case Kind::Null:
        break;  // TOML 没有 null：静默跳过比写坏文件好（本程序不产生 null）
      case Kind::Scalar:
        out += format_key(it.key()) + " = " + format_scalar(v) + "\n";
        break;
      case Kind::ScalarArray:
      case Kind::EmptyArray:
        out += format_key(it.key()) + " = " + format_inline_array(v) + "\n";
        break;
      case Kind::Object:
      case Kind::TableArray:
        break;  // 第二趟处理
      default:
        error = "unsupported value at " + join_path(path) + (path.empty() ? "" : ".") +
                it.key() + " (mixed array / non-object)";
        return false;
    }
  }
  return dump_children(obj, path, out, error);
}

// ────────────────────────────── 解析 ──────────────────────────────

size_t line_at(const std::string& text, size_t pos) {
  size_t line = 1;
  for (size_t i = 0; i < pos && i < text.size(); ++i) {
    if (text[i] == '\n') ++line;
  }
  return line;
}

bool hex_value(char c, int& out) {
  if (c >= '0' && c <= '9') { out = c - '0'; return true; }
  if (c >= 'a' && c <= 'f') { out = c - 'a' + 10; return true; }
  if (c >= 'A' && c <= 'F') { out = c - 'A' + 10; return true; }
  return false;
}

void append_utf8(std::string& out, uint32_t cp) {
  if (cp <= 0x7F) {
    out.push_back(static_cast<char>(cp));
  } else if (cp <= 0x7FF) {
    out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp <= 0xFFFF) {
    out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else {
    out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  }
}

bool parse_decimal_integer(const std::string& token, json& out) {
  std::string s;
  s.reserve(token.size());
  for (const char c : token) {
    if (c != '_') s.push_back(c);
  }
  if (s.empty()) return false;

  bool negative = false;
  size_t start = 0;
  if (s[0] == '+' || s[0] == '-') {
    negative = s[0] == '-';
    start = 1;
  }
  int base = 10;
  if (s.size() > start + 2 && s[start] == '0') {
    const char lead = s[start + 1];
    if (lead == 'x' || lead == 'X') { base = 16; start += 2; }
    else if (lead == 'o' || lead == 'O') { base = 8; start += 2; }
    else if (lead == 'b' || lead == 'B') { base = 2; start += 2; }
  }
  if (start >= s.size()) return false;

  // 一律先按无符号解析：能放进 uint64 的十进制整数不一定放得进 int64
  // （如毫秒时间戳的上界），落成 float 会丢精度。
  errno = 0;
  char* end = nullptr;
  const unsigned long long magnitude = std::strtoull(s.c_str() + start, &end, base);
  if (errno != 0 || end == nullptr || *end != '\0') return false;
  constexpr unsigned long long kInt64Max =
      static_cast<unsigned long long>(std::numeric_limits<int64_t>::max());
  if (negative) {
    if (magnitude > kInt64Max + 1ULL) return false;
    out = static_cast<int64_t>(0ULL - magnitude);
    return true;
  }
  if (magnitude <= kInt64Max) {
    out = static_cast<int64_t>(magnitude);
  } else {
    out = static_cast<uint64_t>(magnitude);
  }
  return true;
}

bool parse_float(const std::string& token, json& out) {
  if (token == "inf" || token == "+inf") { out = std::numeric_limits<double>::infinity(); return true; }
  if (token == "-inf") { out = -std::numeric_limits<double>::infinity(); return true; }
  if (token == "nan" || token == "+nan" || token == "-nan") {
    out = std::numeric_limits<double>::quiet_NaN();
    return true;
  }
  std::string s;
  s.reserve(token.size());
  for (const char c : token) {
    if (c != '_') s.push_back(c);
  }
  if (s.find('.') == std::string::npos && s.find('e') == std::string::npos &&
      s.find('E') == std::string::npos) {
    return false;  // 没小数点/指数的是整数（或日期时间），不归浮点管
  }
  errno = 0;
  char* end = nullptr;
  const double value = std::strtod(s.c_str(), &end);
  if (errno != 0 || end == s.c_str() || end == nullptr || *end != '\0') return false;
  out = value;
  return true;
}

// 递归下降解析器：整篇文本一次扫过，游标 i 单调前进，不做回溯。
class Parser {
 public:
  Parser(const std::string& text, std::string* error) : text_(text), error_(error) {}

  bool run(json& out) {
    json root = json::object();
    json* table = &root;

    while (true) {
      skip_ws();
      if (eof()) break;
      if (text_[i_] == '#') {
        skip_to_line_end();
        continue;
      }
      if (text_[i_] == '[') {
        std::vector<std::string> path;
        bool array_table = false;
        if (!parse_table_header(path, array_table)) return false;
        if (path.empty()) return fail("empty table header");
        if (array_table) {
          table = append_table_array(root, path);
        } else {
          table = resolve_table(root, path);
        }
        if (table == nullptr) return fail("table header conflicts with existing value");
      } else {
        std::vector<std::string> path;
        if (!parse_key_path(path)) return false;
        skip_spaces();
        if (eof() || text_[i_] != '=') return fail("expected '=' after key");
        ++i_;
        json value;
        if (!parse_value(value)) return false;
        if (!assign(*table, path, std::move(value))) {
          return fail("key path conflicts with existing value");
        }
      }
      skip_spaces();
      if (!eof() && text_[i_] == '#') skip_to_line_end();
      if (!eof() && text_[i_] == '\r') ++i_;  // 容忍 CRLF 配置文件
      if (!eof() && text_[i_] != '\n') return fail("unexpected trailing characters");
    }
    out = std::move(root);
    return true;
  }

 private:
  bool eof() const { return i_ >= text_.size(); }

  bool fail(const std::string& message) {
    if (error_ != nullptr) {
      *error_ = "toml line " + std::to_string(line_at(text_, i_)) + ": " + message;
    }
    return false;
  }

  void skip_spaces() {
    while (!eof() && (text_[i_] == ' ' || text_[i_] == '\t')) ++i_;
  }

  void skip_ws() {
    while (!eof()) {
      const char c = text_[i_];
      if (c == ' ' || c == '\t' || c == '\r' || c == '\n') { ++i_; continue; }
      if (c == '#') { skip_to_line_end(); continue; }
      break;
    }
  }

  void skip_to_line_end() {
    while (!eof() && text_[i_] != '\n') ++i_;
  }

  bool parse_key_segment(std::string& segment) {
    if (eof()) return fail("expected key");
    if (text_[i_] == '"') {
      json value;
      if (!parse_basic_string(value)) return false;
      segment = value.get<std::string>();
      return true;
    }
    if (text_[i_] == '\'') {
      json value;
      if (!parse_literal_string(value)) return false;
      segment = value.get<std::string>();
      return true;
    }
    const size_t start = i_;
    while (!eof()) {
      const char c = text_[i_];
      const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                      (c >= '0' && c <= '9') || c == '_' || c == '-';
      if (!ok) break;
      ++i_;
    }
    if (i_ == start) return fail("expected key");
    segment = text_.substr(start, i_ - start);
    return true;
  }

  bool parse_key_path(std::vector<std::string>& path) {
    path.clear();
    while (true) {
      skip_spaces();
      std::string segment;
      if (!parse_key_segment(segment)) return false;
      path.push_back(std::move(segment));
      skip_spaces();
      if (!eof() && text_[i_] == '.') { ++i_; continue; }
      return true;
    }
  }

  bool parse_table_header(std::vector<std::string>& path, bool& array_table) {
    array_table = (i_ + 1 < text_.size() && text_[i_ + 1] == '[');
    i_ += array_table ? 2 : 1;
    if (!parse_key_path(path)) return false;
    skip_spaces();
    if (array_table) {
      if (i_ + 1 >= text_.size() || text_[i_] != ']' || text_[i_ + 1] != ']') {
        return fail("expected ']]' to close table array header");
      }
      i_ += 2;
    } else {
      if (eof() || text_[i_] != ']') return fail("expected ']' to close table header");
      ++i_;
    }
    return true;
  }

  bool parse_basic_string(json& out) {
    ++i_;  // 开引号
    std::string s;
    while (!eof()) {
      const char c = text_[i_++];
      if (c == '"') { out = std::move(s); return true; }
      if (c != '\\') {
        if (c == '\n') return fail("unescaped newline in string");
        s.push_back(c);
        continue;
      }
      if (eof()) break;
      const char esc = text_[i_++];
      switch (esc) {
        case '"': s.push_back('"'); break;
        case '\\': s.push_back('\\'); break;
        case 'b': s.push_back('\b'); break;
        case 'f': s.push_back('\f'); break;
        case 'n': s.push_back('\n'); break;
        case 'r': s.push_back('\r'); break;
        case 't': s.push_back('\t'); break;
        case 'u':
        case 'U': {
          const int digits = (esc == 'u') ? 4 : 8;
          uint32_t code = 0;
          for (int k = 0; k < digits; ++k) {
            if (eof()) return fail("truncated unicode escape");
            int digit = 0;
            if (!hex_value(text_[i_], digit)) return fail("invalid unicode escape");
            ++i_;
            code = (code << 4) | static_cast<uint32_t>(digit);
          }
          append_utf8(s, code);
          break;
        }
        default:
          return fail(std::string("unsupported escape sequence \\") + esc);
      }
    }
    return fail("unterminated string");
  }

  bool parse_literal_string(json& out) {
    ++i_;  // 开引号
    const size_t start = i_;
    while (!eof() && text_[i_] != '\'') {
      if (text_[i_] == '\n') return fail("unescaped newline in literal string");
      ++i_;
    }
    if (eof()) return fail("unterminated literal string");
    out = text_.substr(start, i_ - start);
    ++i_;
    return true;
  }

  bool parse_bare_value(json& out) {
    const size_t start = i_;
    while (!eof()) {
      const char c = text_[i_];
      if (c == ',' || c == ']' || c == '}' || c == '#' || c == ' ' || c == '\t' ||
          c == '\r' || c == '\n') {
        break;
      }
      ++i_;
    }
    if (i_ == start) return fail("expected value");
    const std::string token = text_.substr(start, i_ - start);
    if (token == "true") { out = true; return true; }
    if (token == "false") { out = false; return true; }
    if (parse_decimal_integer(token, out)) return true;
    if (parse_float(token, out)) return true;
    out = token;  // 日期时间等本子集不解释的字面量：原样保留为字符串
    return true;
  }

  bool parse_value(json& out) {
    skip_ws();
    if (eof()) return fail("expected value");
    const char c = text_[i_];
    if (c == '"') {
      if (text_.compare(i_, 3, "\"\"\"") == 0) return fail("multiline strings are not supported");
      return parse_basic_string(out);
    }
    if (c == '\'') {
      if (text_.compare(i_, 3, "'''") == 0) return fail("multiline strings are not supported");
      return parse_literal_string(out);
    }
    if (c == '[') return parse_array(out);
    if (c == '{') return parse_inline_table(out);
    return parse_bare_value(out);
  }

  bool parse_array(json& out) {
    ++i_;  // '['
    json array = json::array();
    while (true) {
      skip_ws();
      if (eof()) return fail("unterminated array");
      if (text_[i_] == ']') { ++i_; out = std::move(array); return true; }
      json item;
      if (!parse_value(item)) return false;
      array.push_back(std::move(item));
      skip_ws();
      if (eof()) return fail("unterminated array");
      if (text_[i_] == ',') { ++i_; continue; }
      if (text_[i_] == ']') { ++i_; out = std::move(array); return true; }
      return fail("expected ',' or ']' in array");
    }
  }

  bool parse_inline_table(json& out) {
    ++i_;  // '{'
    json table = json::object();
    skip_ws();
    if (!eof() && text_[i_] == '}') { ++i_; out = std::move(table); return true; }
    while (true) {
      skip_ws();
      std::vector<std::string> path;
      if (!parse_key_path(path)) return false;
      skip_spaces();
      if (eof() || text_[i_] != '=') return fail("expected '=' in inline table");
      ++i_;
      json value;
      if (!parse_value(value)) return false;
      if (!assign(table, path, std::move(value))) return fail("key path conflicts in inline table");
      skip_ws();
      if (eof()) return fail("unterminated inline table");
      if (text_[i_] == ',') { ++i_; continue; }
      if (text_[i_] == '}') { ++i_; out = std::move(table); return true; }
      return fail("expected ',' or '}' in inline table");
    }
  }

  // 沿路径下钻：遇到数组取最后一个元素（对应 `[[a.b]]` 之后 `[a.b.c]` 指向最后一个元素的规范语义）。
  static json* step_into(json* cur, const std::string& segment) {
    if (cur == nullptr) return nullptr;
    if (cur->is_array()) {
      if (cur->empty()) return nullptr;
      cur = &cur->back();
    }
    if (!cur->is_object()) return nullptr;
    return &(*cur)[segment];
  }

  static json* resolve_table(json& root, const std::vector<std::string>& path) {
    json* cur = &root;
    for (const std::string& segment : path) {
      cur = step_into(cur, segment);
      if (cur == nullptr) return nullptr;
    }
    if (cur->is_null()) *cur = json::object();
    if (!cur->is_object()) {
      if (!cur->is_array()) return nullptr;
      if (cur->empty()) return nullptr;
      cur = &cur->back();
      if (!cur->is_object()) return nullptr;
    }
    return cur;
  }

  static json* append_table_array(json& root, const std::vector<std::string>& path) {
    std::vector<std::string> parent(path.begin(), path.end() - 1);
    json* holder = &root;
    for (const std::string& segment : parent) {
      holder = step_into(holder, segment);
      if (holder == nullptr) return nullptr;
    }
    if (holder->is_array()) {
      if (holder->empty()) return nullptr;
      holder = &holder->back();
    }
    if (!holder->is_object()) return nullptr;
    json& array = (*holder)[path.back()];
    if (array.is_null()) array = json::array();
    if (!array.is_array()) return nullptr;
    array.push_back(json::object());
    return &array.back();
  }

  static bool assign(json& table, const std::vector<std::string>& path, json value) {
    if (path.empty()) return false;
    json* cur = &table;
    for (size_t k = 0; k + 1 < path.size(); ++k) {
      cur = step_into(cur, path[k]);
      if (cur == nullptr) return false;
      if (cur->is_null()) *cur = json::object();
    }
    if (cur->is_array()) {
      if (cur->empty()) return false;
      cur = &cur->back();
    }
    if (!cur->is_object()) return false;
    (*cur)[path.back()] = std::move(value);
    return true;
  }

  const std::string& text_;
  std::string* error_ = nullptr;
  size_t i_ = 0;
};

}  // namespace

bool dump(const nlohmann::json& value, std::string& out, std::string* error) {
  out.clear();
  if (!value.is_object()) {
    if (error != nullptr) *error = "top-level TOML value must be a table";
    return false;
  }
  std::string body;
  std::string message;
  if (!dump_table_body(value, {}, body, message)) {
    if (error != nullptr) *error = message;
    return false;
  }
  const size_t start = body.find_first_not_of('\n');
  out = (start == std::string::npos) ? std::string() : body.substr(start);
  return true;
}

bool parse(const std::string& text, nlohmann::json& out, std::string* error) {
  Parser parser(text, error);
  return parser.run(out);
}

}  // namespace toml_lite
