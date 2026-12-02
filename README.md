# 睡鼠管家（Dormouse）

睡鼠管家是 Windows 托盘工具，可在本机设置休眠与定时唤醒、管理显示器亮度和音量，并使用热键与截图。程序保持 `hibernate-ctl.exe` 文件名（兼容既有配置与自动更新），目前仍是**未发布的早期拆分版**。远控首发仅开放在本机明确配对后远程设置绝对音量；其他旧客户端远控命令暂不支持。

## 先在本机运行

需要 Windows x64、Visual Studio 2022 的“使用 C++ 的桌面开发”工作负载、Windows SDK 和 CMake 3.21 或更新版本。在仓库根目录运行：

```powershell
cmake -S . -B build -A x64
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure --no-tests=error
.\build\bin\Release\hibernate-ctl.exe --version
.\build\bin\Release\hibernate-ctl.exe
```

**程序默认离线**（远控后端 `none`），以上命令不含任何云端代码。要启用远控，按[插件说明](cloud/README.md)以 `-DHIBERNATE_CTL_REMOTE_BACKEND=supabase` 构建并配置实例地址与密钥，再通过网页配对。本机配对需要确认一次，之后网页只能对已授权设备使用当前支持的音量命令。唤醒定时器效果受机器固件和 Windows 电源策略影响。

## 发行状态与许可

尚无公开 Release，也未确认根许可证，请勿将当前本地 ZIP 视作正式发行版。第三方组件的来源记录见[第三方声明](THIRD_PARTY_NOTICES.md)（应用图标与界面图形均为本项目自绘素材）。远控边界、状态和旧设备迁移方案见[远控协议](docs/remote-protocol.md)。
