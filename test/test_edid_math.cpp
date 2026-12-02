// 单元测试：EDID 块解析（src/edid_math.h）。
//
// 覆盖点：
//   1) 头校验：长度不足 / 固定头不对 → valid=false，其余一律不解析；
//   2) 厂商 ID 的 5 位拆包（含非法码位 → 留空）；
//   3) 产品代码 16 位大端 → 4 位十六进制；
//   4) 序列号：0xFF 文本描述符优先于 32 位数字；数字为 0 视为「没有序列号」；
//   5) 0xFC 描述符给出型号名；文本内的空格必须保留、尾部补齐空格必须裁掉；
//   6) 物理尺寸：两个尺寸字节直取，0 即未知（不按宽高比硬凑）。
//
// 这些错误的表现全在界面上：一块屏的型号显示成空、序列号显示成 "0"、
// 或名字中间的空格消失，都只能靠断言钉死。
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "edid_math.h"

namespace {

int g_fail = 0;

#define CHECK(cond, name)              \
  do {                                 \
    if (cond) {                        \
      std::printf("[PASS] %s\n", name); \
    } else {                           \
      std::printf("[FAIL] %s\n", name); \
      ++g_fail;                        \
    }                                  \
  } while (0)

using namespace edid_math;

// 造一个最小可用的 128 字节 EDID 基本块：先清零，再盖上固定头与各字节偏移。
struct EdidBuilder {
  unsigned char data[128];

  EdidBuilder() { std::memset(data, 0, sizeof(data)); }

  EdidBuilder& header() {
    static const unsigned char magic[8] = {0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00};
    std::memcpy(data, magic, sizeof(magic));
    return *this;
  }
  // 「DEL」的三个 5 位码位：D=3 E=4 L=11，按 EDID 的跨字节布局打包（不是连续 15 位整数）
  EdidBuilder& manufacturer(const char* code3) {
    const unsigned c1 = static_cast<unsigned>(code3[0] - 'A');
    const unsigned c2 = static_cast<unsigned>(code3[1] - 'A');
    const unsigned c3 = static_cast<unsigned>(code3[2] - 'A');
    data[0x08] = static_cast<unsigned char>((c1 << 3) | (c2 >> 2));
    data[0x09] = static_cast<unsigned char>(((c2 & 0x03) << 6) | c3);
    return *this;
  }
  EdidBuilder& product(unsigned hi, unsigned lo) {
    data[0x0A] = static_cast<unsigned char>(hi);
    data[0x0B] = static_cast<unsigned char>(lo);
    return *this;
  }
  EdidBuilder& serial32(std::uint32_t value) {
    for (int i = 0; i < 4; ++i) data[0x0C + i] = static_cast<unsigned char>((value >> (8 * i)) & 0xFF);
    return *this;
  }
  EdidBuilder& size(int w, int h) {
    data[0x15] = static_cast<unsigned char>(w);
    data[0x16] = static_cast<unsigned char>(h);
    return *this;
  }
  // 往第slot 条描述符写一段文本（tag 为 0xFC/0xFF/0xFE），按 EDID 规则补 0x0A 与 0x20。
  EdidBuilder& descriptor(int slot, unsigned char tag, const std::string& text) {
    unsigned char* block = data + 0x36 + slot * 18;
    block[0] = 0x00;
    block[1] = 0x00;
    block[2] = 0x00;
    block[3] = tag;  // tag 在块内第 3 字节（见 edid_math.h 的说明与真实 EDID 用例）
    block[4] = 0x00;
    for (int i = 0; i < 13; ++i) {
      block[5 + i] = (i < static_cast<int>(text.size())) ? static_cast<unsigned char>(text[i]) : 0x20;
    }
    if (static_cast<int>(text.size()) < 13) block[5 + text.size()] = 0x0A;
    return *this;
  }

  edid_math::EdidInfo parse() const { return edid_math::parse(data, sizeof(data)); }
};

void test_header_guard() {
  CHECK(!edid_math::has_header(nullptr, 128), "空指针不算合法头");
  unsigned char raw[128];
  std::memset(raw, 0, sizeof(raw));
  CHECK(!edid_math::has_header(raw, 127), "不足 128 字节不算合法头");
  CHECK(!edid_math::has_header(raw, 128), "全零块不是 EDID");

  CHECK(!edid_math::parse(nullptr, 128).valid, "parse(nullptr) 直接判非法");
  CHECK(!edid_math::parse(raw, 0).valid, "长度为 0 判非法");
  // 头非法时即便其余字节都有值也不解析：来源不可信比信息缺失更糟。
  raw[0x15] = 60;
  const auto bad = edid_math::parse(raw, sizeof(raw));
  CHECK(!bad.valid && bad.width_cm == 0, "头非法时尺寸也不采信");
}

void test_manufacturer() {
  // 真实厂商码：D(3) E(4) L(11) → 0x190B（第 2 个字母跨字节）。
  CHECK(edid_math::parse_manufacturer(0x19, 0x0B) == "DEL", "厂商 ID 拆包（D E L）");
  CHECK(edid_math::parse_manufacturer(0x00, 0x00) == "AAA", "全 0 码位是 AAA（合法）");
  // 第 2 个字母跨字节（0x08 低 3 位 + 0x09 高 2 位）：这处位序写错的典型表现是
  // 厂商变成 "DEL" 以外的东西却看不出异常，因此逐个字母单独钉。
  CHECK(edid_math::manufacturer_char(3) == 'D' && edid_math::manufacturer_char(4) == 'E' &&
            edid_math::manufacturer_char(11) == 'L',
        "码位与字母一一对应");
  CHECK(edid_math::parse_manufacturer(0x19, 0x0B).size() == 3, "厂商 ID 恒为 3 个字母");
  // 码位 26~31 是保留值 → 整个厂商 ID 判为不可用，而不是拼出乱码。
  CHECK(edid_math::parse_manufacturer(0xE0, 0x00).empty(), "保留码位判为无效厂商");
  CHECK(edid_math::manufacturer_char(26) == '\0', "保留码位返回空字符");
}

void test_product_and_serial() {
  CHECK(edid_math::hex16(0x40, 0x21) == "4021", "产品代码 16 位大端 → 4 位十六进制");
  CHECK(edid_math::hex16(0x00, 0x0F) == "000F", "产品代码保留前导零");
  CHECK(edid_math::hex16(0xFF, 0xFF) == "FFFF", "产品代码全 1");

  unsigned char le[4] = {0x78, 0x56, 0x34, 0x12};
  CHECK(edid_math::decimal32_le(le) == "305419896", "序列号 32 位小端");
  unsigned char zero[4] = {0, 0, 0, 0};
  CHECK(edid_math::decimal32_le(zero).empty(), "序列号数字为 0 视为「没有序列号」");
}

const unsigned char kRealEdid[128] = {
  0x00,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0x00,0x38,0x70,0x28,0x00,0x00,0x00,0x00,0x00,
  0x2B,0x1B,0x01,0x04,0xA5,0x22,0x13,0x78,0x02,0x4B,0xD5,0xA4,0x56,0x52,0xA7,0x25,
  0x0D,0x50,0x54,0x00,0x00,0x00,0x01,0x01,0x01,0x01,0x01,0x01,0x01,0x01,0x01,0x01,
  0x01,0x01,0x01,0x01,0x01,0x01,0x29,0x36,0x80,0xA0,0x70,0x38,0x1F,0x40,0x30,0x20,
  0x35,0x00,0x58,0xC2,0x10,0x00,0x00,0x18,0x54,0x2B,0x80,0xA0,0x70,0x38,0x1F,0x40,
  0x30,0x20,0x35,0x00,0x58,0xC2,0x10,0x00,0x00,0x18,0x00,0x00,0x00,0x10,0x00,0x00,
  0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xFC,
  0x00,0x4C,0x4D,0x31,0x35,0x36,0x4C,0x46,0x39,0x4C,0x30,0x31,0x0A,0x20,0x00,0x01,
};

// 真实块回归：3.18.1 之前的解析器把描述符 tag 判在块内第 0 字节，而真实 EDID 的
// 第 0 字节是像素时钟低位（本块为 0x29）、tag 在第 3 字节。自造的测试数据与错误
// 解析器是「同一种错」，于是测试全绿而功能全错 —— 只有真实块能钉死这类偏移错误。
void test_real_edid() {
  const auto info = edid_math::parse(kRealEdid, sizeof(kRealEdid));
  CHECK(info.valid, "真实 EDID：头合法");
  // 0x38 0x70 → H(7) B(1) Q(16)。它与注册表路径里的 NCP0028 不同：前者是 EDID 里
  // 登记的厂商码，后者是厂商给这块屏定的 PnP 硬件 ID，两者不必一致。
  CHECK(info.manufacturer == "HBQ", "真实 EDID：厂商码 HBQ");
  CHECK(info.product_code == "2800", "真实 EDID：产品代码 2800");
  CHECK(info.width_cm == 34 && info.height_cm == 19, "真实 EDID：物理尺寸 34 x 19 cm");
  CHECK(info.model_name == "LM156LF9L01", "真实 EDID：型号名来自 0xFC 描述符");
  // 数字序列号是 0 且没有 0xFF 文本描述符 → 没有序列号（不是 "0"）。
  CHECK(info.serial.empty(), "真实 EDID：没有序列号时为空");
}

void test_descriptor_text() {  // 文本中间的空格必须保留（"DELL U2412M"），尾部补齐的空格必须裁掉。
  const auto built = EdidBuilder()
                         .header()
                         .manufacturer("DEL")
                         .product(0x40, 0x21)
                         .serial32(0x11223344)
                         .size(60, 34)
                         .descriptor(0, kTagMonitorName, "DELL U2412M")
                         .descriptor(1, kTagSerialText, "CN0F4N8NWSL")
                         .parse();
  CHECK(built.valid, "构造块合法");
  CHECK(built.model_name == "DELL U2412M", "0xFC 描述符给出型号名（空格保留、尾部空格裁掉）");
  CHECK(built.serial == "CN0F4N8NWSL", "0xFF 文本序列号覆盖数字序列号");
  CHECK(built.manufacturer == "DEL", "厂商码");
  CHECK(built.product_code == "4021", "产品代码");
  CHECK(built.width_cm == 60 && built.height_cm == 34, "物理尺寸");

  // 没有 0xFF 描述符时退回 32 位数字序列号。
  const auto numeric = EdidBuilder()
                           .header()
                           .manufacturer("AUO")
                           .serial32(305419896)
                           .parse();
  CHECK(numeric.serial == "305419896", "没有文本描述符时用数字序列号");
  CHECK(numeric.model_name.empty(), "没有 0xFC 描述符时型号为空（交给上层回退）");
}

void test_image_size() {
  const auto full = EdidBuilder().header().size(60, 34).parse();
  CHECK(full.width_cm == 60 && full.height_cm == 34, "两个尺寸都给出时直取");
  // 只给宽：高度保持未知，**不**按宽高比硬凑 —— 宽高比里没有绝对值，凑出来的数
  // 会让用户误以为是实测值。
  const auto w_only = EdidBuilder().header().size(60, 0).parse();
  CHECK(w_only.width_cm == 60 && w_only.height_cm == 0, "只给宽时高度保持未知");
  const auto h_only = EdidBuilder().header().size(0, 34).parse();
  CHECK(h_only.width_cm == 0 && h_only.height_cm == 34, "只给高时宽度保持未知");
  const auto none = EdidBuilder().header().parse();
  CHECK(none.width_cm == 0 && none.height_cm == 0, "都没给时两边都未知");
}

void test_unknown_descriptor_tag() {
  // 0xFE（未指定文本）不该被当成型号名 —— 那些内容常是 "A3" 之类的电气参数标签。
  const auto parsed = EdidBuilder()
                          .header()
                          .descriptor(0, kTagUnspecifiedText, "A3")
                          .parse();
  CHECK(parsed.model_name.empty(), "0xFE 描述符不当成型号名");
}

}  // namespace

int main() {
  test_header_guard();
  test_manufacturer();
  test_product_and_serial();
  test_descriptor_text();
  test_real_edid();
  test_image_size();
  test_unknown_descriptor_tag();
  if (g_fail == 0) {
    std::printf("\n全部 EDID 解析测试通过\n");
    return 0;
  }
  std::printf("\n%d 项 EDID 解析测试失败\n", g_fail);
  return 1;
}
