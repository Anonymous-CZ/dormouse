// 应用数据与配置存储实现（路径与格式说明见 config_store.h）。
#include "config_store.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <system_error>
#include <vector>

#include <shlobj.h>
#include <windows.h>

#include "nlohmann/json.hpp"
#include "toml_lite.h"

namespace config_store {
namespace {

constexpr const wchar_t* kAppFolderName = L"hibernate-ctl";
constexpr const wchar_t* kConfigFileName = L"config.toml";
constexpr const wchar_t* kLegacySettingsFileName = L"settings.json";

// 读取文件全部字节。失败返回空 vector。
std::vector<char> read_file(const std::wstring& path) {
  std::ifstream in(std::filesystem::path(path), std::ios::binary | std::ios::ate);
  if (!in) {
    return {};
  }
  std::streamsize size = in.tellg();
  if (size < 0) {
    return {};
  }
  in.seekg(0, std::ios::beg);
  std::vector<char> buf(static_cast<size_t>(size));
  in.read(buf.data(), size);
  if (!in) {
    return {};
  }
  return buf;
}

// 去除 UTF-8 BOM（EF BB BF）。
std::string strip_bom(const std::vector<char>& buf) {
  if (buf.size() >= 3 && static_cast<unsigned char>(buf[0]) == 0xEF &&
      static_cast<unsigned char>(buf[1]) == 0xBB &&
      static_cast<unsigned char>(buf[2]) == 0xBF) {
    return std::string(buf.begin() + 3, buf.end());
  }
  return std::string(buf.begin(), buf.end());
}

// 先写同目录临时文件再原子改名：写一半掉电/崩溃不会留下半截配置。
bool write_file_atomic(const std::wstring& path, const std::string& content) {
  const std::wstring temp = path + L".tmp";
  {
    std::ofstream out(std::filesystem::path(temp), std::ios::binary | std::ios::trunc);
    if (!out) {
      return false;
    }
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.flush();
    if (!out.good()) {
      out.close();
      DeleteFileW(temp.c_str());
      return false;
    }
  }
  if (MoveFileExW(temp.c_str(), path.c_str(),
                  MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == 0) {
    DeleteFileW(temp.c_str());
    return false;
  }
  return true;
}

bool dir_exists(const std::wstring& path) {
  const DWORD attr = GetFileAttributesW(path.c_str());
  return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY);
}

bool file_exists(const std::wstring& path) {
  const DWORD attr = GetFileAttributesW(path.c_str());
  return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

bool ensure_dir(const std::wstring& path) {
  if (dir_exists(path)) {
    return true;
  }
  std::error_code ec;
  std::filesystem::create_directories(std::filesystem::path(path), ec);
  return !ec && dir_exists(path);
}

// Known Folder（尊重组策略/漫游重定向，比直接读环境变量可靠）。失败返回空串。
std::wstring known_folder(REFKNOWNFOLDERID id) {
  PWSTR raw = nullptr;
  std::wstring base;
  if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_CREATE, nullptr, &raw)) && raw != nullptr) {
    base.assign(raw);
  }
  if (raw != nullptr) {
    CoTaskMemFree(raw);
  }
  return base;
}

std::wstring env_dir(const wchar_t* name) {
  wchar_t buf[MAX_PATH] = {0};
  const DWORD n = GetEnvironmentVariableW(name, buf, MAX_PATH);
  if (n == 0 || n >= MAX_PATH) {
    return {};
  }
  return std::wstring(buf, n);
}

std::wstring exe_dir() {
  wchar_t exe[MAX_PATH] = {0};
  const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
  if (n == 0 || n >= MAX_PATH) {
    return {};
  }
  std::wstring path(exe, n);
  const size_t pos = path.find_last_of(L'\\');
  if (pos == std::wstring::npos) {
    return {};
  }
  path.resize(pos);
  return path;
}

// <base>\hibernate-ctl；目录建不出来（无权限 / 盘符失效）返回空串让调用方继续回退。
std::wstring app_dir_under(const std::wstring& base) {
  if (base.empty()) {
    return {};
  }
  std::wstring dir = base;
  while (!dir.empty() && (dir.back() == L'\\' || dir.back() == L'/')) {
    dir.pop_back();
  }
  if (dir.empty()) {
    return {};
  }
  dir += L"\\";
  dir += kAppFolderName;
  return ensure_dir(dir) ? dir : std::wstring();
}

std::wstring resolve_app_data_dir() {
  // 1) %APPDATA%（漫游）：首选，设置随账号漫游。
  if (std::wstring dir = app_dir_under(known_folder(FOLDERID_RoamingAppData)); !dir.empty()) {
    return dir;
  }
  if (std::wstring dir = app_dir_under(env_dir(L"APPDATA")); !dir.empty()) {
    return dir;
  }
  // 2) %LOCALAPPDATA%（本机）：漫游目录被重定向或不可写时退到本机。
  if (std::wstring dir = app_dir_under(known_folder(FOLDERID_LocalAppData)); !dir.empty()) {
    return dir;
  }
  if (std::wstring dir = app_dir_under(env_dir(L"LOCALAPPDATA")); !dir.empty()) {
    return dir;
  }
  // 3) 兜底：exe 同目录（便携 / 受限环境），再不行用当前目录。
  if (std::wstring dir = app_dir_under(exe_dir()); !dir.empty()) {
    return dir;
  }
  return L".";
}

// 旧版 settings.json 是 JSON；解析失败按「没有可迁移内容」处理。
nlohmann::json parse_settings_json(const std::vector<char>& buf) {
  if (buf.empty()) {
    return nlohmann::json::object();
  }
  try {
    nlohmann::json j = nlohmann::json::parse(strip_bom(buf));
    if (!j.is_object()) {
      return nlohmann::json::object();
    }
    return j;
  } catch (const std::exception&) {
    return nlohmann::json::object();
  }
}

}  // namespace

std::wstring app_data_dir() {
  // 函数级 static：C++11 起初始化线程安全，解析只做一次。
  static const std::wstring dir = resolve_app_data_dir();
  return dir;
}

std::wstring config_path() {
  return app_data_dir() + L"\\" + kConfigFileName;
}

std::wstring data_file_path(const wchar_t* name) {
  if (name == nullptr) return {};
  return app_data_dir() + L"\\" + name;
}

std::string read_text_file(const std::wstring& path) {
  if (path.empty()) return {};
  const std::vector<char> buf = read_file(path);
  if (buf.empty()) return {};
  return strip_bom(buf);  // 用户可能用记事本打开过（默认加 BOM）
}

bool write_text_file_atomic(const std::wstring& path, const std::string& utf8) {
  if (path.empty()) return false;
  return write_file_atomic(path, utf8);
}

std::vector<std::wstring> legacy_data_dirs() {
  std::vector<std::wstring> dirs;
  const auto push = [&dirs](const std::wstring& dir) {
    if (dir.empty()) return;
    if (std::find(dirs.begin(), dirs.end(), dir) != dirs.end()) return;
    dirs.push_back(dir);
  };
  push(exe_dir());  // 3.4.x 及更早的首选位置：exe 同目录
  if (const std::wstring base = known_folder(FOLDERID_RoamingAppData); !base.empty()) {
    push(base + L"\\" + kAppFolderName);  // 老回退位（3.5.0 起同时是新位置）
  }
  return dirs;
}

std::wstring ensure_config_file() {
  const std::wstring path = config_path();
  if (file_exists(path)) {
    return path;
  }
  std::string text;
  std::string error;
  if (toml_lite::dump(load_settings(), text, &error)) {
    if (text.empty()) {
      // 空文件与「文件不存在」在读取时无法区分（会重跑一次迁移），写行注释占位。
      text = "# hibernate-ctl configuration (TOML)\n";
    }
    write_file_atomic(path, text);
  }
  return path;
}

nlohmann::json load_settings() {
  const std::vector<char> buf = read_file(config_path());
  if (!buf.empty()) {
    nlohmann::json parsed;
    std::string error;
    if (toml_lite::parse(strip_bom(buf), parsed, &error)) {
      return parsed;
    }
    // 解析失败不改写文件（可能是用户手改出了语法错误），按无配置处理让程序还能启动。
    return nlohmann::json::object();
  }

  // 文件不存在：一次性把旧版 settings.json 迁移成 config.toml（旧文件保留，便于回滚）。
  const std::wstring current = app_data_dir();
  for (const std::wstring& dir : legacy_data_dirs()) {
    if (dir == current) {
      continue;
    }
    const nlohmann::json legacy = parse_settings_json(read_file(dir + L"\\" + kLegacySettingsFileName));
    if (legacy.empty()) {
      continue;
    }
    save_settings(legacy);
    return legacy;
  }
  return nlohmann::json::object();
}

bool save_settings(const nlohmann::json& settings) {
  if (!settings.is_object()) {
    return false;
  }
  std::string text;
  std::string error;
  if (!toml_lite::dump(settings, text, &error)) {
    return false;
  }
  return write_text_file_atomic(config_path(), text);
}

}  // namespace config_store
