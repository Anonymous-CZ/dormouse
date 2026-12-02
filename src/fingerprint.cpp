// 机器指纹采集实现。
#include "fingerprint.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <string>

#include "crypto.h"

#ifdef _MSC_VER
#pragma comment(lib, "advapi32.lib")
#endif

#include <windows.h>
#include <winioctl.h>
#include <intrin.h>

namespace fingerprint {
namespace {

// CPUID leaf 1 中提取 family/model/stepping。
struct CpuInfo {
  unsigned family = 0;
  unsigned model = 0;
  unsigned stepping = 0;
  unsigned feature_eax = 0;
  unsigned feature_edx = 0;
};

// 通用 CPUID 读取（leaf + subleaf）。
void cpu_id_ex(int leaf, int subleaf, int* a, int* b, int* c, int* d) {
  int regs[4];
  __cpuidex(regs, leaf, subleaf);
  *a = regs[0];
  *b = regs[1];
  *c = regs[2];
  *d = regs[3];
}

CpuInfo read_cpu_info() {
  CpuInfo info;
  int a = 0, b = 0, c = 0, d = 0;
  cpu_id_ex(1, 0, &a, &b, &c, &d);
  info.feature_eax = static_cast<unsigned>(a);
  info.feature_edx = static_cast<unsigned>(d);
  unsigned stepping = static_cast<unsigned>(a) & 0xF;
  unsigned base_model = (static_cast<unsigned>(a) >> 4) & 0xF;
  unsigned base_family = (static_cast<unsigned>(a) >> 8) & 0xF;
  unsigned ext_model = (static_cast<unsigned>(a) >> 16) & 0xF;
  unsigned ext_family = (static_cast<unsigned>(a) >> 20) & 0xFF;
  info.family = base_family + (base_family == 0xF ? ext_family : 0);
  info.model = base_model + ((base_family == 0xF || base_family == 6) ? (ext_model << 4) : 0);
  info.stepping = stepping;
  return info;
}

// CPUID 0x80000002..0x80000004 品牌字符串（48 字节 ASCII）。
std::string read_brand_string() {
  int a = 0, b = 0, c = 0, d = 0;
  cpu_id_ex(0x80000000, 0, &a, &b, &c, &d);
  unsigned max_ext = static_cast<unsigned>(a);
  if (max_ext < 0x80000004) {
    return "";
  }
  char brand[49] = {0};
  int* words = reinterpret_cast<int*>(brand);
  for (unsigned leaf = 0x80000002; leaf <= 0x80000004; ++leaf) {
    cpu_id_ex(static_cast<int>(leaf), 0, &a, &b, &c, &d);
    words[(leaf - 0x80000002) * 4 + 0] = a;
    words[(leaf - 0x80000002) * 4 + 1] = b;
    words[(leaf - 0x80000002) * 4 + 2] = c;
    words[(leaf - 0x80000002) * 4 + 3] = d;
  }
  std::string s(brand);
  // 去掉首尾空白
  size_t start = s.find_first_not_of(" \t\r\n");
  if (start == std::string::npos) {
    return "";
  }
  size_t end = s.find_last_not_of(" \t\r\n");
  return s.substr(start, end - start + 1);
}

// 二进制转 hex 小写。
std::string to_hex(const unsigned char* data, size_t len) {
  static const char* kHex = "0123456789abcdef";
  std::string out;
  out.reserve(len * 2);
  for (size_t i = 0; i < len; ++i) {
    out.push_back(kHex[(data[i] >> 4) & 0xF]);
    out.push_back(kHex[data[i] & 0xF]);
  }
  return out;
}

std::string to_hex(const std::string& s) {
  return to_hex(reinterpret_cast<const unsigned char*>(s.data()), s.size());
}

// CPU 标识串：family_model_step:xxxxxx|brand:<brand hex>。
// 按 K2「简化为 hex 串」，brand 字节以 hex 表示，避免引入非 ASCII。
std::string read_cpu_id() {
  CpuInfo info = read_cpu_info();
  char fm[32];
  snprintf(fm, sizeof(fm), "%02x%02x%02x", info.family & 0xFF, info.model & 0xFF, info.stepping & 0xFF);
  std::string brand = read_brand_string();
  std::string id = "family_model_step:" + std::string(fm);
  if (!brand.empty()) {
    id += "|brand:" + to_hex(brand);
  }
  return id;
}

// 宽字符串 → UTF-8。失败时返回空串。
std::string wide_to_utf8(const std::wstring& w) {
  if (w.empty()) {
    return "";
  }
  int size = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
  if (size <= 0) {
    return "";
  }
  std::string out(static_cast<size_t>(size) - 1, '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, &out[0], size, nullptr, nullptr);
  return out;
}

// 读取注册表 REG_SZ 值（WOW64 64 位视图），失败返回空串。
std::string reg_read_sz(HKEY root, const wchar_t* subkey, const wchar_t* name) {
  HKEY key = nullptr;
  LONG r = RegOpenKeyExW(root, subkey, 0, KEY_READ | KEY_WOW64_64KEY, &key);
  if (r != ERROR_SUCCESS) {
    return "";
  }
  DWORD type = 0;
  DWORD size = 0;
  r = RegQueryValueExW(key, name, nullptr, &type, nullptr, &size);
  if (r != ERROR_SUCCESS || type != REG_SZ || size < 2) {
    RegCloseKey(key);
    return "";
  }
  std::wstring buf(static_cast<size_t>(size / sizeof(wchar_t)), L'\0');
  r = RegQueryValueExW(key, name, nullptr, &type, reinterpret_cast<LPBYTE>(&buf[0]), &size);
  RegCloseKey(key);
  if (r != ERROR_SUCCESS) {
    return "";
  }
  // 截断尾部 \0
  size_t len = wcslen(buf.c_str());
  buf.resize(len);
  std::string s = wide_to_utf8(buf);
  // 序列号通常为 ASCII；极端情况下保留可打印字符
  for (char& ch : s) {
    if (static_cast<unsigned char>(ch) < 0x20) {
      ch = ' ';
    }
  }
  return s;
}

// 主板/整机序列号：SystemSerialNumber 优先，BaseBoardSerialNumber 兜底。
std::string read_board_serial() {
  const wchar_t* kBiosKey = L"HARDWARE\\DESCRIPTION\\System\\BIOS";
  std::string s = reg_read_sz(HKEY_LOCAL_MACHINE, kBiosKey, L"SystemSerialNumber");
  if (!s.empty()) {
    return s;
  }
  return reg_read_sz(HKEY_LOCAL_MACHINE, kBiosKey, L"BaseBoardSerialNumber");
}

// 系统盘序列号：IOCTL_STORAGE_QUERY_PROPERTY。失败返回空串。
std::string read_disk_serial() {
  HANDLE h = CreateFileW(L"\\\\.\\PhysicalDrive0", 0,
                         FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
  if (h == INVALID_HANDLE_VALUE) {
    return "";
  }

  BYTE buf[1024] = {0};
  STORAGE_PROPERTY_QUERY query;
  std::memset(&query, 0, sizeof(query));
  query.PropertyId = StorageDeviceProperty;
  query.QueryType = PropertyStandardQuery;

  DWORD bytes = 0;
  BOOL ok = DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query), buf,
                            sizeof(buf), &bytes, nullptr);
  CloseHandle(h);
  if (!ok || bytes < sizeof(STORAGE_DEVICE_DESCRIPTOR)) {
    return "";
  }
  STORAGE_DEVICE_DESCRIPTOR* desc = reinterpret_cast<STORAGE_DEVICE_DESCRIPTOR*>(buf);
  if (desc->SerialNumberOffset == 0 ||
      desc->SerialNumberOffset >= sizeof(buf)) {
    return "";
  }
  const char* p = reinterpret_cast<const char*>(buf) + desc->SerialNumberOffset;
  // SerialNumber 为定长 ASCII（可能不满 0 结尾，安全取 40 字节内）
  std::string s;
  for (int i = 0; i < 40 && p[i] != '\0'; ++i) {
    s.push_back(p[i]);
  }
  return s;
}

// 注册表 MachineGuid（降级链兜底）。
std::string read_machine_guid() {
  return reg_read_sz(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Cryptography", L"MachineGuid");
}

std::string lowercase(const std::string& s) {
  std::string out = s;
  std::transform(out.begin(), out.end(), out.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return out;
}

}  // namespace

std::string machine_id() {
  std::string cpu = read_cpu_id();
  std::string board = read_board_serial();
  std::string disk = read_disk_serial();

  // K2：CPUID 的 family_model_step 恒非空，视为常量背景；
  // 只有当主板/系统盘序列号都取不到时才降级到 MachineGuid 兜底。
  std::string input;
  if (board.empty() && disk.empty()) {
    input = cpu + "|guid|" + read_machine_guid();
  } else {
    input = cpu + "|" + board + "|" + disk;
  }
  input = lowercase(input);
  std::string full = crypto::sha256_hex(input);
  return full.substr(0, 32);
}

std::string machine_id_hash() {
  return crypto::sha256_hex(machine_id());
}

std::string machine_id_digest() {
  return machine_id().substr(0, 8);
}

}  // namespace fingerprint
