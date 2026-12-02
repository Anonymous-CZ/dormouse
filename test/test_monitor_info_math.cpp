// 单元测试：显示器身份信息的分级回退（src/monitor_info_math.h）。
//
// 覆盖点：
//   1)逐字段回退：高优先级来源只补空位，不覆盖已有值；
//   2) 典型混搭场景：WMI 给了序列号但没给型号 → 结果是「低优先级的型号 + 高优先级的序列号」；
//  3) 尺寸成对取：半个尺寸视为「没给」，让低优先级的完整尺寸补上；两个半尺寸不拼接；
//   4) 型号兜底：厂商 + 产品代码拼装、只有其一、都没有时返回空；
//   5) 占位名（Generic PnP Monitor）不算型号：让位给下一级来源，全是占位名才兜底；
//   6) 全部来源皆空 → 仍是空（上层据此显示「未知」）。
//
// 这些逻辑一旦写错，界面上表现为「明明有序列号却显示未知」或「型号被低优先级的
// 粗略值覆盖」，属于看截图很难发现的错误，必须靠断言钉死。
#include <cstdio>
#include <string>
#include <vector>

#include "monitor_info_math.h"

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

using monitor_info_math::fallback_model;
using monitor_info_math::Identity;
using monitor_info_math::is_placeholder_name;
using monitor_info_math::merge_sources;

Identity make(std::string model, std::string vendor, std::string product,
              std::string serial, int w = 0, int h = 0) {
  Identity id;
  id.model_name = std::move(model);
  id.manufacturer = std::move(vendor);
  id.product_code = std::move(product);
  id.serial = std::move(serial);
  id.width_cm = w;
  id.height_cm = h;
  return id;
}

void test_single_source() {
  Identity out;
  std::vector<Identity> sources{make("DELL U2412M", "Dell Inc.", "U2412M", "CN0F4N8NWSL", 0, 0)};
  merge_sources(out, sources);
  CHECK(out.model_name == "DELL U2412M" && out.serial == "CN0F4N8NWSL", "单一来源原样落地");
  CHECK(out.width_cm == 0 && out.height_cm == 0, "来源没给尺寸则保持未知");
}

void test_priority_order() {
  Identity out;
  // WMI 友好名完整但没有序列号；EDID 恰好补上序列号。整块替换会把序列号丢掉。
  std::vector<Identity> sources{make("DELL U2412M", "Dell Inc.", "U2412M", ""),
                               make("", "DEL", "4021", "CN0F4N8NWSL")};
  merge_sources(out, sources);
  CHECK(out.model_name == "DELL U2412M", "高优先级的型号不被低优先级覆盖");
  CHECK(out.serial == "CN0F4N8NWSL", "低优先级补上了高优先级缺的序列号");
  CHECK(out.manufacturer == "Dell Inc.", "制造商同样取高优先级");
  CHECK(out.product_code == "U2412M", "产品代码同样取高优先级");
}

void test_partial_source() {
  Identity out;
  // 最典型的混搭：WMI 有序列号、型号为空（EDID 友好名缺失的屏就是这样）。
  std::vector<Identity> sources{make("", "", "", "305419896"),
                               make("DELL U2412M", "DEL", "4021", ""),
                               make("Generic PnP Monitor", "", "", "")};
  merge_sources(out, sources);
  CHECK(out.serial == "305419896", "序列号取自最高优先级来源");
  CHECK(out.model_name == "DELL U2412M", "型号取自第一个给出它的来源（不是最差那个）");
  CHECK(out.manufacturer == "DEL", "制造商取自第一个给出它的来源");
}

void test_placeholder_name() {
  CHECK(is_placeholder_name(""), "空串算「没给」");
  CHECK(is_placeholder_name("Generic PnP Monitor"), "Generic PnP Monitor 是占位名");
  CHECK(is_placeholder_name("generic monitor"), "大小写不敏感");
  CHECK(is_placeholder_name("  Generic PnP Monitor  "), "前后空白不影响判定");
  CHECK(!is_placeholder_name("LM156LF9L01"), "真实型号不是占位名");
  CHECK(!is_placeholder_name("Generic Paper Monitor XL"), "含 generic 的真实型号仍按真名处理");
  CHECK(is_placeholder_name("  未知显示器  "), "中文占位名也在名单里");

  // 占位名不得赢下优先级：WMI 给出占位名、EDID 给出真型号时，取真型号。
  Identity merged;
  merge_sources(merged, {make("Generic PnP Monitor", "", "", "", 0, 0),
                         make("LM156LF9L01", "HBQ", "2800", "", 34, 19)});
  CHECK(merged.model_name == "LM156LF9L01", "占位名让位给下一级来源的真实型号");
  CHECK(merged.width_cm == 34 && merged.height_cm == 19, "占位名来源的其它字段不影响合并");

  // 全链路都是占位名时，才轮到「厂商 + 产品代码」兜底，而不是把占位名显示出去。
  Identity all_generic;
  merge_sources(all_generic, {make("Generic PnP Monitor", "", "", "", 0, 0),
                               make("generic monitor", "", "", "", 0, 0)});
  CHECK(all_generic.model_name.empty(), "全是占位名时型号仍为空");
  CHECK(fallback_model(all_generic).empty(), "全是占位名时兜底也是空（界面显示未知）");
}
void test_size_pairing() {
  // 尺寸是成对的字段：半个尺寸直接视为「该来源没给」，让低优先级的完整尺寸补上。
  Identity half;
  merge_sources(half, {make("", "", "", "", 60, 0), make("", "", "", "", 59, 34)});
  CHECK(half.width_cm == 59 && half.height_cm == 34, "半个尺寸会被更完整的来源补上");

  // 两个来源各给半个：都不采纳（不拼成 60 × 34 这种凭空凑出来的组合）。
  Identity both_half;
  merge_sources(both_half, {make("", "", "", "", 60, 0), make("", "", "", "", 0, 34)});
  CHECK(both_half.width_cm == 0 && both_half.height_cm == 0, "两个半尺寸不互相拼接");

  // 高优先级有完整尺寸：低优先级不得覆盖。
  Identity full;
  merge_sources(full, {make("", "", "", "", 60, 34), make("", "", "", "", 59, 34)});
  CHECK(full.width_cm == 60 && full.height_cm == 34, "完整尺寸不被覆盖");
}

void test_fallback_model() {
  Identity both;
  both.manufacturer = "DEL";
  both.product_code = "4021";
  CHECK(fallback_model(both) == "DEL 4021", "型号兜底 = 制造商 + 产品代码");

  Identity product_only;
  product_only.product_code = "4021";
  CHECK(fallback_model(product_only) == "4021", "没有制造商时只给产品代码");

  Identity vendor_only;
  vendor_only.manufacturer = "DEL";
  CHECK(fallback_model(vendor_only) == "DEL", "没有产品代码时只给制造商");

  Identity none;
  CHECK(fallback_model(none).empty(), "什么都没有时兜底也是空（上层显示「未知」）");
}

void test_all_empty() {
  Identity out;
  merge_sources(out, {make("", "", "", ""), make("", "", "", "", 0, 0)});
  CHECK(out.model_name.empty() && out.manufacturer.empty() && out.serial.empty() &&
            out.width_cm == 0 && out.height_cm == 0,
        "全部来源皆空时仍为空，不产生假数据");
  merge_sources(out, {});
  CHECK(out.model_name.empty(), "来源列表为空不会崩");
}

}  // namespace

int main() {
  test_single_source();
  test_priority_order();
  test_partial_source();
  test_placeholder_name();
  test_size_pairing();
  test_fallback_model();
  test_all_empty();
  if (g_fail == 0) {
    std::printf("\n全部屏幕信息回退测试通过\n");
    return 0;
  }
  std::printf("\n%d 项屏幕信息回退测试失败\n", g_fail);
  return 1;
}