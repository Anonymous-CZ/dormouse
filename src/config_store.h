// 应用数据与配置存储。
//
// 路径（3.5.0 起）：`%APPDATA%\hibernate-ctl\config.toml`（漫游，随域账号同步）。
// 漫游目录不可用/不可写时依次退到 `%LOCALAPPDATA%\hibernate-ctl`、exe 同目录、当前目录，
// 每次都会实际尝试建目录，建不出来才继续回退，避免把配置写到没权限的位置后静默失败。
// 3.4.x 及更早版本把 `settings.json` 放在 exe 同目录（老回退位是 `%APPDATA%\hibernate-ctl`），
// 首次加载时会把老文件内容迁移成 config.toml，老文件保留以便回滚。
//
// 格式：TOML（子集见 toml_lite.h）。选择 TOML 而不是 JSON 的原因是配置文件是给人看的，
// 注释与 `key = value` 形态比转义密集的 JSON 更适合手改；读写仍统一走 nlohmann::json 树，
// 调用方无感知。
//
// 全程以 std::wstring 传递路径，文件 I/O 走 std::filesystem::path / W API，
// 避免非 ASCII 用户名/目录（ANSI 代码页）导致读写失败。
// 读取容忍 UTF-8 BOM；写入 UTF-8 无 BOM，且先写临时文件再原子改名。
#pragma once

#include <string>
#include <vector>

#include "nlohmann/json.hpp"

namespace config_store {

// 实际应用数据目录（上面回退链解析出的最终路径，UTF-16）。
std::wstring app_data_dir();

// 配置文件路径（<app_data_dir>\config.toml）。
std::wstring config_path();

// 数据目录下的任意数据文件路径（<app_data_dir>\<name>）。name 由调用方写死（ASCII）。
// 给「不该混进人手改的 config.toml」的结构化数据用（目前是 plans.json）。
std::wstring data_file_path(const wchar_t* name);

// 读取 UTF-8 文本文件（容忍 BOM）。文件不存在 / 读取失败返回空串。
std::string read_text_file(const std::wstring& path);

// 原子写入 UTF-8 文本（先写同目录临时文件再改名，写一半掉电不会留下半截文件）。
// 返回是否成功。调用方必须传完整路径（一般来自 data_file_path / config_path）。
bool write_text_file_atomic(const std::wstring& path, const std::string& utf8);

// 确保配置文件存在（不存在则按当前设置写出，含迁移结果），返回其路径。
// 供「打开配置」按钮使用：编辑器打开一个不存在的路径会直接报错。
std::wstring ensure_config_file();

// 旧版数据目录（exe 同目录 + 老 AppData 回退位），仅用于一次性迁移。
// 已包含 app_data_dir() 自身（调用方自行跳过）。
std::vector<std::wstring> legacy_data_dirs();

// ---- GUI 设置（config.toml）----
// 通用键值存储：themeMode / autostart / minimizeToTray / remindEnabled /
// remindSec / deviceName / programControl 等。全部容忍缺失（返回空 json 时由调用方取默认值）。

// 读取全部设置（文件缺失/损坏返回空对象；缺失时先尝试从旧版 settings.json 迁移）。
nlohmann::json load_settings();

// 整体保存设置。返回是否成功。
bool save_settings(const nlohmann::json& settings);

}  // namespace config_store
