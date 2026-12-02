// 单元测试：设备认领状态映射与设备码规范化（device_auth.h）。
//
// device_auth.h 只依赖标准库（不 include <windows.h>、不碰注册表/文件），
// 因此本测试可独立链接、不需要任何 .cpp —— 与 test_dpi_math 同款「零依赖头」做法。
//
// 重点钉死 cloud_state_from_status 的全部分支：这套映射直接决定主页「确认认领」
// 按钮的反馈文案，一旦把 bound_other / 空状态误判成 claimed，用户会以为设备已认领，
// 而实际收不到任何远程指令 —— 这类「静默错报」必须在单测里挡住。
//
// 未覆盖 display_code：它定义在 device_auth.cpp，链接它会连带拉入 Win32/注册表依赖，
// 与「纯头文件单测」的定位冲突。
#include <cstdio>
#include <string>

#include "device_auth.h"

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

// RPC status 字符串 → CloudState。
void test_cloud_state_from_status() {
  using device_auth::CloudState;
  using device_auth::cloud_state_from_status;

  CHECK(cloud_state_from_status("claimed") == CloudState::Claimed,
        "claimed -> Claimed");
  CHECK(cloud_state_from_status("pending") == CloudState::Pending,
        "pending -> Pending");
  // 同码异机：云端可能顺带把该行置为 disabled，本机不可用，需重置设备码。
  CHECK(cloud_state_from_status("bound_other") == CloudState::Disabled,
        "bound_other -> Disabled");
  // register_device 会把 disabled 设备重置回 pending，故这个值只是兜底分支。
  CHECK(cloud_state_from_status("disabled") == CloudState::Disabled,
        "disabled -> Disabled");
  // 空响应体（HTTP 204 / 无 status 字段）无法判定：绝不能当成已认领。
  CHECK(cloud_state_from_status("") == CloudState::Unknown, "empty -> Unknown");
  CHECK(cloud_state_from_status("not_found") == CloudState::Unknown,
        "not_found -> Unknown");
  CHECK(cloud_state_from_status("unknown") == CloudState::Unknown,
        "unknown -> Unknown");
  // 大小写敏感：RPC 只返回小写，这里不允许「顺手」放宽，避免放过脏数据。
  CHECK(cloud_state_from_status("Claimed") == CloudState::Unknown,
        "Claimed (uppercase) -> Unknown");
  CHECK(cloud_state_from_status("claimed ") == CloudState::Unknown,
        "trailing space -> Unknown");
}

// 规范化：去连字符/空白 + 转大写（用户从网页端粘贴的码可能带空格）。
void test_normalize_code() {
  using device_auth::normalize_code;

  CHECK(normalize_code("dc-2h4k-9m7p-qr3t-wx8y") == "DC2H4K9M7PQR3TWX8Y",
        "normalize lowers + strips dashes");
  CHECK(normalize_code(" DC-2H4K-9M7P-QR3T-WX8Y ") == "DC2H4K9M7PQR3TWX8Y",
        "normalize strips surrounding spaces");
  CHECK(normalize_code("") == "", "normalize empty stays empty");
}

// 合法性：长度固定 18、DC 前缀、只用无歧义字母表（不含 I/O/S/V/Z）。
void test_is_valid_code() {
  using device_auth::is_valid_code;

  CHECK(is_valid_code("DC2H4K9M7PQR3TWX8Y"), "valid DC code accepted");
  CHECK(!is_valid_code("DC2H4K9M7PQR3TWX8"), "17 chars rejected");
  CHECK(!is_valid_code("DC2H4K9M7PQR3TWX8YZ"), "19 chars rejected");
  CHECK(!is_valid_code("HC2H4K9M7PQR3TWX8Y"), "non-DC prefix rejected");
  // 易混淆字符不在字母表里，必须挡住手抄/OCR 误读。
  CHECK(!is_valid_code("DC2H4K9M7PQR3TWX8I"), "ambiguous I rejected");
  CHECK(!is_valid_code("DC2H4K9M7PQR3TWX8O"), "ambiguous O rejected");
  CHECK(!is_valid_code("dc2h4k9m7pqr3twx8y"),
        "lowercase rejected (must normalize first)");
}

}  // namespace

int main() {
  test_cloud_state_from_status();
  test_normalize_code();
  test_is_valid_code();
  if (g_fail == 0) {
    std::printf("\n全部设备认领状态测试通过\n");
    return 0;
  }
  std::printf("\n%d 项设备认领状态测试失败\n", g_fail);
  return 1;
}
