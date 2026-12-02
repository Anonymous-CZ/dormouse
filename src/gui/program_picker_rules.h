// 软件选择（挑 exe）后的字段派生规则 —— 纯字符串，无 Windows 依赖。
//
// 刻意不 include <windows.h>、不碰 COM / 文件系统 / UiState：
//   * program_picker.cpp 负责「取原始数据」（系统选择框 + exe 版本资源）；
//   * 本头负责「原始数据 → 表单字段」的合并规则，是同一套规则被实现与
//     test_program_picker 共享的唯一真源。
// 之所以要单独抽出来测：名称是「描述 → 产品名 → 文件名」三级回退，
// 且 program_store 对名称有 120 字节上限，回退链或裁剪出错时表现为
// 「选了 exe 却保存失败 / 名称变成乱码」这类静默故障。
#pragma once

#include <cstddef>
#include <string>

namespace gui {
namespace program_picker_rules {

// 名称字段上限，与 program_store::validate_profile 的 kMaxNameLength 对齐。
// 版本资源里的 FileDescription 可能是很长的一句话，超限会被保存校验拒绝，
// 因此派生阶段就要裁剪（见 truncate_utf8）。
constexpr std::size_t kMaxNameBytes = 120;

namespace detail {

// ASCII 空白（版本资源里的描述偶尔带首尾空格/换行，会让「非空判断」误判）。
inline bool is_ascii_space(char c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

inline std::string trim(const std::string& text) {
  std::size_t begin = 0;
  while (begin < text.size() && is_ascii_space(text[begin])) ++begin;
  std::size_t end = text.size();
  while (end > begin && is_ascii_space(text[end - 1])) --end;
  return text.substr(begin, end - begin);
}

// 按字节上限截断，但切点必须落在 UTF-8 字符边界上：
// 直接把第 n 个字节切断会让中文变成半个字符（后续 WideCharToMultiByte /
// 落盘 / 界面显示全是乱码）。text[cut] 是第一个不纳入结果的字节，
// 若它是续字节（10xxxxxx）说明前一个字符被切开了，向左回退到前导字节。
inline std::string truncate_utf8(const std::string& text, std::size_t max_bytes) {
  if (text.size() <= max_bytes) return text;
  std::size_t cut = max_bytes;
  while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) --cut;
  return text.substr(0, cut);
}

}  // namespace detail

// 路径 → 文件名（含扩展名）。同时认反斜杠与正斜杠：
// 用户可能从别处粘贴正斜杠路径。UTF-8 多字节序列的字节值都 >= 0x80，
// 不会与 '\\' / '/' 混淆，按字节查找是安全的。
inline std::string file_name(const std::string& path_utf8) {
  const std::size_t pos = path_utf8.find_last_of("\\/");
  return pos == std::string::npos ? path_utf8 : path_utf8.substr(pos + 1);
}

// 去扩展名：只去掉最后一段（"app.tar.gz" → "app.tar"，与资源管理器一致）。
// 前导点（".gitconfig"）不算扩展名分隔符，否则文件名会被整段吃掉。
inline std::string exe_stem(const std::string& filename_utf8) {
  const std::size_t pos = filename_utf8.find_last_of('.');
  if (pos == std::string::npos || pos == 0) return filename_utf8;
  return filename_utf8.substr(0, pos);
}

// 名称回退链：文件描述 → 产品名 → 文件名去扩展名。
// 前两级空白串按「缺失」处理：版本资源里写了个空格的名字不该覆盖文件名。
// 结果统一裁剪到 kMaxNameBytes（保存时不会再因名称过长失败）。
inline std::string derive_name(const std::string& file_description_utf8,
                               const std::string& product_name_utf8,
                               const std::string& filename_utf8) {
  std::string name = detail::trim(file_description_utf8);
  if (name.empty()) name = detail::trim(product_name_utf8);
  if (name.empty()) name = exe_stem(filename_utf8);
  return detail::truncate_utf8(name, kMaxNameBytes);
}

// 进程名恒为 exe 文件名（保持大小写原样）：program_control 用 _wcsicmp 比对，
// 且「产品名」绝不能当作进程名 —— 二者在多数软件里并不相同（如 Chrome.exe vs Google Chrome）。
inline std::string derive_process_name(const std::string& filename_utf8) {
  return filename_utf8;
}

// 工作目录 = exe 所在文件夹；无目录部分时返回空串（交由用户手填，
// 空值在 program_store 里是合法的）。
// 尾部分隔符按「目录形态路径」处理：整串即目录，去掉分隔符返回，
// 避免产出 "C:\a\b\" 这种带尾分隔符的值。
inline std::string derive_working_directory(const std::string& full_path_utf8) {
  if (full_path_utf8.empty()) return {};
  const std::size_t last = full_path_utf8.find_last_of("\\/");
  if (last == std::string::npos) return {};
  if (last + 1 == full_path_utf8.size()) {
    const std::size_t end = full_path_utf8.find_last_not_of("\\/");
    if (end == std::string::npos) return {};  // 全是分隔符（"\\" / "//"）
    return full_path_utf8.substr(0, end + 1);
  }
  return full_path_utf8.substr(0, last);
}

}  // namespace program_picker_rules
}  // namespace gui
