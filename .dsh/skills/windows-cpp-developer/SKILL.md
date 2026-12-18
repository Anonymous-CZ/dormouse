---
name: windows-cpp-developer
description: 睡鼠管家（dormouse）的 Windows 原生 C++ 开发技能。用于编写、重构、审查 src/ 下的 Win32 代码（托盘、DDC/CI 亮度、WASAPI 音量、WMI、电源计划、全局钩子、热键、截图、自绘 UI），以及为纯逻辑头补写单元测试。本项目为 C++17 + MSVC 静态运行时，测试用自研 CHECK 宏而非 Catch2。
---

# Windows C++ 开发（本项目版）

面向本仓库的真实约束，不是通用 C++ 教学。与本文件冲突时以本文件为准。

## 优先级

冲突时按此顺序取舍：

1. 正确性与内存安全
2. Windows 平台正确性与 API 兼容性
3. 架构边界清晰（模块职责、所有权、可单测）
4. 性能与资源占用
5. 可移植性（本项目基本不追求，可放最后）

## 语言与工具链（硬约束）

- **C++17**。`CMAKE_CXX_STANDARD 17` + `CMAKE_CXX_STANDARD_REQUIRED ON`。不要写 concepts / ranges / `std::span` / `std::format` 等 C++20 及以上特性，CI 会直接编译失败。
- MSVC 静态运行时 `MultiThreaded`（Release /MT、Debug /MTd）。不要动态链接 CRT，也不要在 DLL 边界传递所有权。
- 第三方库只有 `third_party/nlohmann/json.hpp`（单头）。**不要用 FetchContent / vcpkg / find_package 拉新依赖**；确有必要时先同步 `THIRD_PARTY_NOTICES.md`。
- 生成器是多配置的 Visual Studio（`-A x64`），构建类型在 `--config` 指定，不要写 `CMAKE_BUILD_TYPE` 逻辑（对 VS 生成器无效）。

## 可单测性是架构要求

本项目大量逻辑错在界面上看不出来（亮度换算不到头、EDID 位序错导致显示成别的型号、唤醒规则少醒一天、滑块越界 NaN）。因此：

- 纯计算/判定逻辑抽成**不 include `<windows.h>`、不碰 COM/DDC/句柄**的头文件（参考 `display_math.h`、`edid_math.h`、`wake_repeat.h`、`power_remind.h`、`metrics_math.h`、`sound_lock_math.h`），由 `test/` 下的可执行目标独立链接验证。
- 测试用自研宏：`CHECK(cond, name)` + `g_fail` 计数，`main` 返回非零表示失败。**不要引入 Catch2 / GoogleTest**（`windows-cpp-developer` 上游版本默认 Catch2，此处已覆盖）。
- 每个 `test/test_*.cpp` 在 `CMakeLists.txt` 里对应一个 `add_executable` + `add_test`；CI 用 `--no-tests=error`，漏注册等于没测试。
- 测试头注释写「防的是什么症状」，不要只写「测试 X 函数」。

## Windows 语义要点

- **句柄与 COM 一律 RAII 封装**：`HANDLE`、`HANDLE`-like（`HBRUSH`/`HFONT`/`HBITMAP`、`HKEY`、`HMONITOR` 查询句柄）、`CoInitializeEx` 配对、`IUnknown` 的 `Release`。禁止裸 `new`/`delete`，除极底层集成外。
- **保留可诊断的错误信息**：`GetLastError()` 必须在任何可能覆盖它的调用前取；`HRESULT` 用 `FAILED()`/`SUCCEEDED()`；失败要对用户给出真因与修法（例如托盘 `Shell_NotifyIcon` 在某些完整性级别下必然失败，`GetLastError=5` 要写进日志并告知真因，不要报「未知错误」）。
- **UI 线程不得做慢调用**：DDC/CI、WMI 查询、`supabase` 轮询、进程枚举等全部放到专用工作线程（现有模式是 `display_host` 后台线程 + 200ms 心跳驱动的状态机）。UI 线程只读缓存快照、只发意图。
- **不要假设主线程即 UI 线程**：窗口消息、`SetTimer`、托盘回调的线程亲和性要显式遵守；跨线程通知一律 `PostMessage`，不要 `SendMessage` 到别的线程。
- **字符串边界**：内部统一 UTF-8（项目约定），与 Win32 W 系列 API 交互处显式转换，禁止 `printf` 式 `%s` 混用宽窄字符。
- **省电与开销**：未启用的功能必须零开销（例如全局热键整组关闭时不安装低级钩子）。轮询/定时器要能解释为什么是这个周期。
- **公开 API 与配置兼容面**：`dormouse.exe` 文件名、`%APPDATA%\dormouse\config.toml` 的键名属于兼容面，改名前先评估迁移（配置层已有 TOML 自动迁移与 `%APPDATA%\hibernate-ctl\` → `%APPDATA%\dormouse\` 的目录迁移，沿用该模式）。`hibernate-ctl` 这个名字只应作为**迁移来源**出现在旧路径/旧键名常量里，新代码不要再引入。

## 审查清单

提交前自查：

- [ ] 新增逻辑里有没有可抽成纯头文件的部分？抽了吗？加测试了吗？
- [ ] 每个 `GetLastError` / `HRESULT` 都在正确时机取了吗？失败路径有可执行提示吗？
- [ ] 资源（句柄、COM、注册表、GDI 对象）在每条返回路径上都释放了吗？
- [ ] 慢调用是否离开了 UI 线程？
- [ ] 用了 C++20 特性吗？（不允许）
- [ ] 新增了依赖吗？（默认不允许）
- [ ] Debug 与 Release 都能构建、都能过 ctest 吗？
