// 设备认证实现：首启生成 DC- 码并落盘 device.json。
#include "device_auth.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>

#include "config_store.h"
#include "crypto.h"
#include "fingerprint.h"
#include "nlohmann/json.hpp"
#include "power.h"
#include "version.h"

#include <windows.h>

namespace device_auth {
namespace {

std::mutex g_mutex;
DeviceIdentity g_identity;
bool g_loaded = false;
CloudState g_cloud = CloudState::Unknown;

// 生成 DC + 16 随机字符（30 字符字母表，≈80bit 熵）。
std::string generate_code() {
  static const char* alphabet = DEVICE_CODE_ALPHABET;
  const size_t len = std::strlen(alphabet);
  std::random_device rd;
  std::mt19937_64 gen(
      (static_cast<uint64_t>(rd()) << 32) ^ static_cast<uint64_t>(rd()) ^
      static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::uniform_int_distribution<size_t> dist(0, len - 1);
  std::string code = "DC";
  for (int i = 0; i < 16; ++i) {
    code.push_back(alphabet[dist(gen)]);
  }
  return code;
}

std::string computer_name() {
  char buf[64] = {0};
  DWORD size = sizeof(buf);
  if (GetComputerNameA(buf, &size)) {
    return std::string(buf, size);
  }
  return "我的电脑";
}

// device.json 路径（与 config.toml 同目录：%APPDATA%\hibernate-ctl）。
std::wstring device_json_path() {
  return config_store::app_data_dir() + L"\\device.json";
}

// 3.5.0 起数据目录移到 %APPDATA%：老版本把 device.json 放在 exe 同目录，
// 这里一次性复制过来，否则用户会被迫重新在网页端认领设备（新码 = 新设备）。
// 只在目标文件缺失时执行，复制失败不致命（会退回生成新码的老路径）。
void adopt_legacy_device_file() {
  const std::wstring target = device_json_path();
  if (GetFileAttributesW(target.c_str()) != INVALID_FILE_ATTRIBUTES) {
    return;
  }
  for (const std::wstring& dir : config_store::legacy_data_dirs()) {
    if (dir == config_store::app_data_dir()) {
      continue;
    }
    const std::wstring source = dir + L"\\device.json";
    if (GetFileAttributesW(source.c_str()) == INVALID_FILE_ATTRIBUTES) {
      continue;
    }
    if (CopyFileW(source.c_str(), target.c_str(), TRUE) != 0) {
      return;
    }
  }
}

bool write_identity(const DeviceIdentity& id) {
  nlohmann::json j;
  j["code"] = id.code;
  j["machineIdHash"] = id.machine_id_hash;
  j["machineIdDigest"] = id.machine_id_digest;
  j["deviceName"] = id.device_name;
  j["createdAtMs"] = id.created_at_ms;
  std::ofstream out(std::filesystem::path(device_json_path()), std::ios::binary | std::ios::trunc);
  if (!out) return false;
  std::string text = j.dump(2);
  out.write(text.data(), static_cast<std::streamsize>(text.size()));
  return out.good();
}

}  // namespace

bool ensure_identity() {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (g_loaded) return true;

  DeviceIdentity id;
  id.machine_id_hash = fingerprint::machine_id_hash();
  id.machine_id_digest = fingerprint::machine_id_digest();
  id.device_name = computer_name();

  adopt_legacy_device_file();

  // 读取已有 device.json
  bool ok = false;
  std::ifstream in(std::filesystem::path(device_json_path()), std::ios::binary);
  if (in) {
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    // 去 BOM
    if (text.size() >= 3 && (unsigned char)text[0] == 0xEF && (unsigned char)text[1] == 0xBB &&
        (unsigned char)text[2] == 0xBF) {
      text = text.substr(3);
    }
    try {
      nlohmann::json j = nlohmann::json::parse(text);
      std::string code = j.value("code", "");
      if (is_valid_code(code)) {
        id.code = code;
        id.created_at_ms = j.value("createdAtMs", static_cast<int64_t>(power::now_epoch_ms()));
        // 允许用户改过计算机名：文件中名字优先
        if (j.contains("deviceName") && j["deviceName"].is_string() && !j["deviceName"].get<std::string>().empty()) {
          id.device_name = j["deviceName"].get<std::string>();
        }
        ok = true;
      }
    } catch (const std::exception&) {
    }
  }

  if (!ok) {
    id.code = generate_code();
    id.created_at_ms = power::now_epoch_ms();
    ok = write_identity(id);
  }

  g_identity = id;
  g_loaded = true;
  return ok;
}

DeviceIdentity identity() {
  std::lock_guard<std::mutex> lock(g_mutex);
  return g_identity;
}

std::string display_code(const std::string& normalized) {
  if (normalized.size() < 18) return normalized;
  return normalized.substr(0, 2) + "-" + normalized.substr(2, 4) + "-" +
         normalized.substr(6, 4) + "-" + normalized.substr(10, 4) + "-" +
         normalized.substr(14, 4);
}

void set_cloud_state(CloudState s) {
  std::lock_guard<std::mutex> lock(g_mutex);
  g_cloud = s;
}

CloudState cloud_state() {
  std::lock_guard<std::mutex> lock(g_mutex);
  return g_cloud;
}

const char* cloud_state_str(CloudState s) {
  switch (s) {
    case CloudState::Pending: return "pending";
    case CloudState::Claimed: return "claimed";
    case CloudState::Disabled: return "disabled";
    default: return "unknown";
  }
}

bool reset_identity() {
  std::lock_guard<std::mutex> lock(g_mutex);
  DeviceIdentity id;
  id.code = generate_code();
  id.machine_id_hash = fingerprint::machine_id_hash();
  id.machine_id_digest = fingerprint::machine_id_digest();
  id.device_name = computer_name();
  id.created_at_ms = power::now_epoch_ms();
  bool ok = write_identity(id);
  if (ok) {
    g_identity = id;
    g_cloud = CloudState::Unknown;
  }
  return ok;
}

}  // namespace device_auth
