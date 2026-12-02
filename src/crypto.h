// 加密原语：Windows CNG（bcrypt.dll）封装。
// 仅暴露三个函数：SHA-256 / HMAC-SHA256 / constant-time 比较。
// 对应架构设计文档 class-diagram 的 CryptoProvider，共享知识 K3。
#pragma once

#include <cstdint>
#include <string>

namespace crypto {

// SHA-256，返回 64 hex 小写。
std::string sha256_hex(const std::string& data);

// HMAC-SHA256，返回 64 hex 小写。key/msg 均按原始字节参与计算。
std::string hmac_sha256_hex(const std::string& key, const std::string& msg);

// 逐字节 constant-time 比较（长度不同立即返回 false）。
bool constant_time_eq(const std::string& a, const std::string& b);

}  // namespace crypto
