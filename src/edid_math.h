// EDID 块解析（纯逻辑，可单测）。
//
// 为什么自己解 EDID：显示器身份信息的三条来源里，WMI（root\wmi 的 WmiMonitorID 等）
// 覆盖不到的场景恰好是最需要补的那些 —— 显示器 OSD 里关掉 EDID、非 WMI 驱动的机器、
// 虚拟显示器。而 EDID 本身就在注册表里（见 display.cpp 的 registry EDID 读取），
// 解它只需要一张固定表，没有任何外部依赖，失败时也只是少几个字段。
//
// 参考 Twinkle Tray 的做法：EDID 是「型号 / 序列号 / 物理尺寸」的最后一道兜底来源，
// 因此这里的产出必须容忍残缺 —— 任何一项读不到就留空，由上层决定显示成什么。
//
// EDID 1.3/1.4 结构（只列用得到的偏移，完整定义见 VESA EDID 标准）：
//   0x00..0x07固定头（00 FF FF FF FF FF FF 00）
//   0x08..0x09 厂商 ID：每字节 5 位、共 10 位，高位在前，0 表示 'A'
//   0x0A..0x0B 产品代码：16 位大端
//   0x0C..0x0F 序列号：32 位小端
//   0x10周、0x11 年、0x12 版本、0x13 修订
//   0x15水平图像尺寸（cm）、0x16 垂直图像尺寸（cm）；任一为 0 即「未定义」
//        （此时宽高比写在**另一个**字节里，见 parse_image_size 的说明）
//   0x36..0x7D 四条 18 字节描述符：0xFC = 显示器名称、0xFF = 序列号文本、0xFE = 未指定文本
//        文本占 13 字节，以 0x0A 结束、其后用 0x20 补齐
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace edid_math {

// EDID 基本块固定 128 字节；带扩展块时后面还有 128 × N。
inline constexpr std::size_t kBaseBlockSize = 128;

// 一条 18 字节描述符的布局：第 0~2 字节是像素时钟与时序标志，**tag 在第 3 字节**，
// 第 4 字节恒为 0，文本占第 5~17 字节（13 字节，以 0x0A 结束、其后用 0x20 补齐）。
//
// tag 的偏移是最容易写错的一处：按块首字节判，真实 EDID 里几乎一条描述符都认不出来
// （笔记本屏的第 0 字节几乎恒为 0x00，那是像素时钟低位）。
inline constexpr std::size_t kDescriptorTagOffset = 3;
inline constexpr std::size_t kDescriptorTextOffset = 5;
inline constexpr std::size_t kDescriptorTextLength = 13;

// 描述符类型标记（描述符的第3 字节）。
inline constexpr unsigned char kTagSerialText = 0xFF;
inline constexpr unsigned char kTagUnspecifiedText = 0xFE;
inline constexpr unsigned char kTagMonitorName = 0xFC;

struct EdidInfo {
  bool valid = false;          // 头合法（有这一项才谈得上解析）
  std::string manufacturer;    // 3 字母厂商码，如 "DEL" / "AUO"
  std::string product_code;    // 4 位十六进制产品代码（大写）
  std::string serial;          // 序列号文本（0xFF 描述符优先，否则 32 位数字）
  std::string model_name;      // 0xFC 描述符里的显示器名称
  int width_cm = 0;            // 物理宽度，0 = 未知
  int height_cm = 0;           // 物理高度，0 = 未知
};

// 厂商 ID 的三个 5 位码位 → 字母。
//
// EDID 用 16 位装 3 个 5 位字母，位序不是「连续 15 位切成三段」，而是：
//   0x08 的 bit7..3 = 第 1 个字母
//   0x08 的 bit2..0 + 0x09 的 bit7..6 = 第 2 个字母（跨字节）
//   0x09 的 bit4..0 = 第 3 个字母
// 写错这段位序是常见错误（D/E/L 会解成别的三个字母），因此单测里用真实厂商码钉死。
// 越界/保留码位（26~31）一律判为无效，调用方据此留空，而不是拼出乱码。
inline char manufacturer_char(unsigned code) {
  return code < 26 ? static_cast<char>('A' + static_cast<int>(code)) : '\0';
}

inline std::string parse_manufacturer(unsigned char hi, unsigned char lo) {
  const unsigned c1 = static_cast<unsigned>(hi >> 3);
  const unsigned c2 = static_cast<unsigned>(((hi & 0x07) << 2) | (lo >> 6));
  const unsigned c3 = static_cast<unsigned>(lo & 0x1F);
  const unsigned codes[3] = {c1, c2, c3};
  std::string out;
  for (const unsigned code : codes) {
    const char ch = manufacturer_char(code);
    if (ch == '\0') return std::string();
    out.push_back(ch);
  }
  return out;
}

// 16 位大端 → 4 位十六进制（大写，厂商标识与产品代码都按这个惯例印在背面）。
inline std::string hex16(unsigned char hi, unsigned char lo) {
  static const char kDigits[] = "0123456789ABCDEF";
  std::string out;
  out.push_back(kDigits[(hi >> 4) & 0x0F]);
  out.push_back(kDigits[hi & 0x0F]);
  out.push_back(kDigits[(lo >> 4) & 0x0F]);
  out.push_back(kDigits[lo & 0x0F]);
  return out;
}

// 32 位小端 → 十进制文本。序列号被固件写成 0 是常态（「没有序列号」），
// 这时返回空串而不是 "0"，免得界面上出现一个看起来像真序列号的 0。
inline std::string decimal32_le(const unsigned char* p) {
  const std::uint32_t value = static_cast<std::uint32_t>(p[0]) |
                              (static_cast<std::uint32_t>(p[1]) << 8) |
                              (static_cast<std::uint32_t>(p[2]) << 16) |
                              (static_cast<std::uint32_t>(p[3]) << 24);
  if (value == 0) return std::string();
  return std::to_string(value);
}

// 描述符文本字段 → std::string。EDID 文本是 ASCII，以 0x0A 结束、其后用 0x20 补齐；
// 空格是文本的一部分（「DELL U2412M」中间就有），所以只在结束后裁掉尾部补齐的空格。
// 非 ASCII 按字节原样保留（固件把 Latin-1 当 ASCII 写时，这是唯一不丢信息的选择）。
inline std::string descriptor_text(const unsigned char* block) {
  std::string out;
  for (std::size_t i = 0; i < kDescriptorTextLength; ++i) {
    const unsigned char ch = block[kDescriptorTextOffset + i];
    if (ch == 0x0A || ch == 0x00) break;
    out.push_back(static_cast<char>(ch));
  }
  while (!out.empty() && out.back() == ' ') out.pop_back();
  return out;
}

// 是否是合法 EDID 头（长度够 + 固定 8 字节对得上）。
inline bool has_header(const unsigned char* data, std::size_t size) {
  if (data == nullptr || size < kBaseBlockSize) return false;
  static const unsigned char kMagic[8] = {0x00, 0xFF, 0xFF, 0xFF,
                                          0xFF, 0xFF, 0xFF, 0x00};
  for (std::size_t i = 0; i < 8; ++i) {
    if (data[i] != kMagic[i]) return false;
  }
  return true;
}

// 物理尺寸：直接取两个尺寸字节，任一为 0 即「未定义」。
//
// 刻意**不**按宽高比反推缺失的一边：EDID 规定尺寸缺失时，宽高比写在**另一个**字节里
// （0x15 为 0 则宽高比在 0x16，0x16 为 0 则在 0x15），而那只是比例、没有绝对值 ——
// 手里没有任何一边的真实厘米数时根本推不出另一边。按比例硬凑一个数出来，
// 反而会让用户以为那是实测值。
inline void parse_image_size(const unsigned char* data, int& width_cm, int& height_cm) {
  width_cm = data[0x15];
  height_cm = data[0x16];
}

// 解析 EDID 基本块。任何一项缺失都只影响该字段，函数本身不失败。
inline EdidInfo parse(const unsigned char* data, std::size_t size) {
  EdidInfo info;
  if (!has_header(data, size)) return info;
  info.valid = true;

  info.manufacturer = parse_manufacturer(data[0x08], data[0x09]);
  info.product_code = hex16(data[0x0A], data[0x0B]);
  info.serial = decimal32_le(data + 0x0C);
  parse_image_size(data, info.width_cm, info.height_cm);

  // 四条描述符：0xFC 给名称、0xFF 给序列号文本。两者可以同时存在，
  // 文本序列号比数字序列号更「像给人看的」，因此它直接覆盖数字版本。
  for (std::size_t i = 0; i < 4; ++i) {
    const unsigned char* block = data + 0x36 + i * 18;
    const std::string text = descriptor_text(block);
    if (text.empty()) continue;
    if (block[kDescriptorTagOffset] == kTagMonitorName) {
            info.model_name = text;
          } else if (block[kDescriptorTagOffset] == kTagSerialText) {
            info.serial = text;
          }
  }
  return info;
}

}  // namespace edid_math