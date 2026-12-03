# 睡鼠管家（Dormouse）

睡鼠管家是 Windows 托盘工具，可在本机设置休眠与定时唤醒、管理显示器亮度和音量，并使用热键与截图。程序名与配置目录（`%APPDATA%\dormouse`）自 3.26.0 起从 hibernate-ctl 全面改名，首次启动自动迁移旧目录；自动升级通道同步改指 `dormouse-paired.exe`（czblog 侧重新登记）。目前仍是**未发布的早期拆分版**。远控 3.26 起开放音量族三条（绝对音量 / 步进 / 静音）；其他旧客户端远控命令暂不支持。

## 先在本机运行

需要 Windows x64、Visual Studio 2022 的“使用 C++ 的桌面开发”工作负载、Windows SDK 和 CMake 3.21 或更新版本。在仓库根目录运行：

```powershell
cmake -S . -B build -A x64
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure --no-tests=error
.\build\bin\Release\dormouse.exe --version
.\build\bin\Release\dormouse.exe
```

**程序默认离线**（远控后端 `none`），以上命令不含任何云端代码。要启用远控，按[插件说明](cloud/README.md)以 `-DDORMOUSE_REMOTE_BACKEND=supabase` 构建并配置实例地址与密钥，再通过网页配对。本机配对需要确认一次，之后网页只能对已授权设备使用当前支持的音量命令。唤醒定时器效果受机器固件和 Windows 电源策略影响。

## 发行资产布局

每个版本 tag（`v<三段版本号>`，与程序版本一致）触发的发布流水线产出：

| 资产 | 内容 | 用途 |
|---|---|---|
| `dormouse-<v>-windows-x64.zip` + `.sha256` | 纯离线版（默认构建） | 手动下载解压运行 |
| `dormouse-<v>-windows-x64-paired.zip` + `.sha256` | 远控版（编译期写入 czblog Supabase 实例） | 需要网页远控的用户 |
| `dormouse.exe` | 裸 EXE（固定名，不带版本后缀，**离线构建**） | 仅手动取用。该构建不含升级模块（`DORMOUSE_SUPABASE_URL` 为空，`updater::enabled()` 为 false），**不能**当自动升级通道 |
| `dormouse-paired.exe` | 裸 EXE（远控构建，与 `-paired.zip` 内的 exe 相同） | 内置自动升级通道：客户端把下载文件直接改名自替换，因此发布记录的 `download_url` 必须指向这个 EXE 而非 zip |

**发布后必须点 Publish release**（流水线创建的是 draft）——draft 资产对匿名用户 404，依赖本仓库资产的站点登记流水线也会拒绝登记。

paired 包的实例地址是编译期常量（`DORMOUSE_SUPABASE_URL` / `KEY`），只面向 czblog 实例；如需连其他后端，按[插件说明](cloud/README.md)自行构建。

**自动升级通道路由**：发布记录（`get_latest_release`）只下发「`https://` 且不以 `.zip` 结尾」的 `download_url`，因此登记时必须填 `dormouse-paired.exe` 的 Release 直链（czblog 侧为发版登记工作流的 `legacy_download_url` 输入）。离线版客户端没有升级模块，本来就不会走这条通道；paired 客户端只会查询自己编译期那份实例的发布记录，不存在被其它实例「劫持升级」的路径。留空 `download_url` 即等于关闭内置自动升级（当前默认状态）。

## 许可

本项目采用 [MIT 许可证](LICENSE)。第三方组件的来源记录见[第三方声明](THIRD_PARTY_NOTICES.md)（应用图标与界面图形均为本项目自绘素材）。远控边界、状态和旧设备迁移方案见[远控协议](docs/remote-protocol.md)。
