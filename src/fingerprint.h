// 机器指纹采集：CPUID + 主板/BIOS 注册表 + 系统盘 IOCTL 序列号。
// 输出 machine_id（SHA-256 前 32 hex 小写），三源全空降级 MachineGuid。
// 对应 class-diagram 的 FingerprintProvider，共享知识 K2。
#pragma once

#include <string>

namespace fingerprint {

// 机器指纹：SHA-256(cpu_id|board_serial|disk_serial) 前 32 hex 小写。
// 三源拼接为 "||"（全空）时降级为 SHA-256("guid|" + MachineGuid) 前 32 hex。
std::string machine_id();

// 库内 machine_id_hash = sha256(machine_id) 全量 64 hex 小写。
std::string machine_id_hash();

// 库内 machine_id_digest = machine_id 前 8 hex。
std::string machine_id_digest();

}  // namespace fingerprint
