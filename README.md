# 睡鼠管家（Dormouse）

睡鼠管家是 Windows 托盘工具，可在本机设置休眠与定时唤醒、管理显示器亮度和音量，并使用热键与截图。程序名与配置目录（`%APPDATA%\dormouse`）自 3.26.0 起从 hibernate-ctl 全面改名，首次启动自动迁移旧目录；自动升级通道自 3.29.0 起直连本仓库的 GitHub Releases，不再需要任何发布登记。目前仍是**未发布的早期拆分版**。远控 3.26 起开放音量族三条（绝对音量 / 步进 / 静音）；其他旧客户端远控命令暂不支持。

截图页「行为」里可打开「截图后滚动页面自动拼接成长图」（3.33.0，默认关闭）：截图完成后 3 秒内向下滚动或翻页（PageDown / 空格 / 下箭头）即进入长截图会话实时拼接，Enter 保存长图、Esc 取消；不滚动就是普通截图。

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

**唤醒有两条通路**（3.38.0 起）：用户态定时器负责从**睡眠**唤醒；机器进了**休眠**时由任务计划程序的「唤醒计算机运行此任务」负责（它让系统设置硬件 RTC 闹钟，休眠也能回来）—— 程序会在任务计划程序里注册一个 `dormouse-wake-<计划 id>` 任务，计划取消或执行后自动注销。到点没醒的计划如实记为「未按时唤醒」，不再显示成「已执行」。

## 发行资产布局

每个版本 tag（`v<三段版本号>`，与程序版本一致）触发的发布流水线产出：

| 资产 | 内容 | 用途 |
|---|---|---|
| `dormouse-<v>-windows-x64.zip` + `.sha256` | 纯离线版（默认构建） | 手动下载解压运行 |
| `dormouse-<v>-windows-x64-paired.zip` + `.sha256` | 远控版（编译期写入 czblog Supabase 实例） | 需要网页远控的用户 |
| `dormouse.exe` | 裸 EXE（固定名，不带版本后缀，**离线构建**） | 仅手动取用。该构建不含升级模块（`updater::enabled()` 要求远控变体且仓库非空，离线构建两条都不满足），**不能**当自动升级通道 |
| `dormouse-paired.exe` | 裸 EXE（远控构建，与 `-paired.zip` 内的 exe 相同） | 内置自动升级通道：客户端把下载文件直接改名自替换，因此升级通道按**资产名精确匹配**这个 EXE（`DORMOUSE_UPDATE_ASSET`），匹配不到就报错而不是退化成挑别的 EXE |

**发布后必须点 Publish release**（流水线创建的是 draft）——draft 对匿名 API 不可见，`/releases/latest` 不会返回它，客户端因此看不到新版。

paired 包的实例地址是编译期常量（`DORMOUSE_SUPABASE_URL` / `KEY`），只面向 czblog 实例；如需连其他后端，按[插件说明](cloud/README.md)自行构建。

**自动升级通道**（3.29.0 起）：paired 客户端直接查 `https://api.github.com/repos/<owner>/<name>/releases/latest`（匿名），从 `assets` 里按文件名精确挑出 `dormouse-paired.exe`，用 `browser_download_url` 下载、用 `size` 与 `digest`（sha256）校验。体积与哈希按**实际下载到的那个版本**的发布记录核对（3.37.x 起）：同名资产被别的版本覆盖时不再拿旧版本的体积去对，新版本会重新取对应记录再校验。**发版无需任何登记**：Release 一 Publish，客户端下次检查即可感知。

- 匿名配额 60 次/小时/IP；客户端缓存 ETag，版本没变时走 `304 Not Modified`，**304 不消耗配额**，因此 24 小时一次的自动检查几乎零成本。
- 仓库地址与资产名是编译期常量（`DORMOUSE_UPDATE_REPO` / `DORMOUSE_UPDATE_ASSET`），留空仓库即关闭内置自动升级。离线构建即使配了仓库也拿不到升级模块——否则它会去下载 paired EXE，把纯离线用户悄悄换成带远控的构建（发版流水线里有断言钉住这条）。
- 代价：失去了「后台停用某条发布记录」的紧急撤回能力。要撤回只能删 Release（tag 仍在）。

## 许可

本项目采用 [MIT 许可证](LICENSE)。第三方组件的来源记录见[第三方声明](THIRD_PARTY_NOTICES.md)（应用图标为本项目自绘，界面图标来自开源 Lucide 图标库）。远控边界、状态和旧设备迁移方案见[远控协议](docs/remote-protocol.md)。
