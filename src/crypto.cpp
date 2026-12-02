// Windows CNG（bcrypt.dll）SHA-256 / HMAC-SHA256 实现。
// 系统 API 零自研密码代码；所有句柄 RAII 包装，任何失败抛 std::runtime_error。
#include "crypto.h"

#include <stdexcept>

// 仅在 MSVC 下用 pragma 指定链接库；MinGW 由 CMake target_link_libraries 处理。
#ifdef _MSC_VER
#pragma comment(lib, "bcrypt.lib")
#endif

#define NT_SUCCESS(Status) (((NTSTATUS)(Status)) >= 0)

// 引入 NTSTATUS 与 CNG 函数原型
#include <windows.h>
#include <bcrypt.h>

namespace crypto {
namespace {

class BcryptHandle {
 public:
  explicit BcryptHandle(BCRYPT_ALG_HANDLE h) : h_(h) {}
  ~BcryptHandle() { BCryptCloseAlgorithmProvider(h_, 0); }
  BcryptHandle(const BcryptHandle&) = delete;
  BcryptHandle& operator=(const BcryptHandle&) = delete;
  BCRYPT_ALG_HANDLE get() const { return h_; }

 private:
  BCRYPT_ALG_HANDLE h_;
};

class HashHandle {
 public:
  explicit HashHandle(BCRYPT_HASH_HANDLE h) : h_(h) {}
  ~HashHandle() { BCryptDestroyHash(h_); }
  HashHandle(const HashHandle&) = delete;
  HashHandle& operator=(const HashHandle&) = delete;
  BCRYPT_HASH_HANDLE get() const { return h_; }

 private:
  BCRYPT_HASH_HANDLE h_;
};

// 创建 SHA-256 算法句柄。is_hmac 为 true 时附加 HMAC 标志（由调用方设置 key）。
BCRYPT_ALG_HANDLE open_sha256(bool is_hmac) {
  BCRYPT_ALG_HANDLE handle = nullptr;
  ULONG flags = 0;
  if (is_hmac) {
    flags |= BCRYPT_ALG_HANDLE_HMAC_FLAG;
  }
  NTSTATUS st = BCryptOpenAlgorithmProvider(&handle, BCRYPT_SHA256_ALGORITHM, nullptr, flags);
  if (!NT_SUCCESS(st)) {
    throw std::runtime_error("BCryptOpenAlgorithmProvider 失败");
  }
  return handle;
}

std::string hex_encode(const unsigned char* bytes, ULONG len) {
  static const char* kHex = "0123456789abcdef";
  std::string out;
  out.reserve(static_cast<size_t>(len) * 2);
  for (ULONG i = 0; i < len; ++i) {
    out.push_back(kHex[(bytes[i] >> 4) & 0xF]);
    out.push_back(kHex[bytes[i] & 0xF]);
  }
  return out;
}

}  // namespace

std::string sha256_hex(const std::string& data) {
  BcryptHandle alg(open_sha256(false));
  BCRYPT_HASH_HANDLE hash = nullptr;
  NTSTATUS st = BCryptCreateHash(alg.get(), &hash, nullptr, 0, nullptr, 0, 0);
  if (!NT_SUCCESS(st)) {
    throw std::runtime_error("BCryptCreateHash 失败");
  }
  HashHandle guard(hash);

  const UCHAR* ptr = reinterpret_cast<const UCHAR*>(data.data());
  ULONG len = static_cast<ULONG>(data.size());
  st = BCryptHashData(hash, const_cast<UCHAR*>(ptr), len, 0);
  if (!NT_SUCCESS(st)) {
    throw std::runtime_error("BCryptHashData 失败");
  }

  UCHAR digest[32];
  st = BCryptFinishHash(hash, digest, sizeof(digest), 0);
  if (!NT_SUCCESS(st)) {
    throw std::runtime_error("BCryptFinishHash 失败");
  }
  return hex_encode(digest, sizeof(digest));
}

std::string hmac_sha256_hex(const std::string& key, const std::string& msg) {
  BcryptHandle alg(open_sha256(true));
  BCRYPT_HASH_HANDLE hash = nullptr;

  // HMAC key 直接经 BCryptCreateHash 的 pbSecret/cbSecret 传入，
  // 不要对 BCRYPT_HASH_LENGTH 调 BCryptSetProperty（该属性只读，会返回
  // STATUS_NOT_SUPPORTED，且本实现从不校验返回值）。
  ULONG key_len = static_cast<ULONG>(key.size());
  NTSTATUS st = BCryptCreateHash(alg.get(), &hash, nullptr, 0,
                                 reinterpret_cast<PUCHAR>(const_cast<char*>(key.data())),
                                 key_len, 0);
  if (!NT_SUCCESS(st)) {
    throw std::runtime_error("BCryptCreateHash(HMAC) 失败");
  }
  HashHandle guard(hash);

  const UCHAR* ptr = reinterpret_cast<const UCHAR*>(msg.data());
  ULONG len = static_cast<ULONG>(msg.size());
  st = BCryptHashData(hash, const_cast<UCHAR*>(ptr), len, 0);
  if (!NT_SUCCESS(st)) {
    throw std::runtime_error("BCryptHashData 失败");
  }

  UCHAR digest[32];
  st = BCryptFinishHash(hash, digest, sizeof(digest), 0);
  if (!NT_SUCCESS(st)) {
    throw std::runtime_error("BCryptFinishHash 失败");
  }
  return hex_encode(digest, sizeof(digest));
}

bool constant_time_eq(const std::string& a, const std::string& b) {
  if (a.size() != b.size()) {
    return false;
  }
  volatile unsigned char diff = 0;
  for (size_t i = 0; i < a.size(); ++i) {
    diff |= static_cast<unsigned char>(a[i]) ^ static_cast<unsigned char>(b[i]);
  }
  return diff == 0;
}

}  // namespace crypto
