---
name: cmake
description: 睡鼠管家（dormouse）的 CMake 构建技能。用于修改根目录 CMakeLists.txt（新增源文件、新增单测目标、调整编译选项、增删 CACHE 变量）、排查 cmake 配置或链接错误、以及处理 Debug/Release 双配置与 MSVC 静态运行时问题。
---

# CMake（本项目版）

本项目是**单文件顶层 `CMakeLists.txt`** + 多配置 Visual Studio 生成器，不是 target-first 的多库工程。改动前先看清现有写法，跟随它，不要引入一套新风格。

## 事实基线

- `cmake_minimum_required(VERSION 3.21)`，`project(hibernate_ctl CXX)`，`include(CTest)`。
- `CMAKE_CXX_STANDARD 17` + `CMAKE_CXX_STANDARD_REQUIRED ON`。
- `CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"`（Release /MT）。
- 唯一产物目标 `hibernate_ctl`，源文件来自 `HIBERNATE_CTL_SOURCES` 列表。
- 约 48 个测试目标，每个 `add_executable(test_xxx test/test_xxx.cpp)` + `add_test(...)`。
- 依赖只有系统库（WinSock2、bcrypt、winhttp、advapi32、powrprof）与 `third_party/nlohmann/json.hpp`。

## 常用命令

```powershell
cmake -S . -B build -A x64
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure --no-tests=error
```

- 生成器是多配置的，**构建类型走 `--config`**。给 VS 生成器传 `-DCMAKE_BUILD_TYPE` 不生效，看到代码里已有相应处理就别"顺手修正"。
- CI 同时跑 Debug 和 Release，本地至少要验证 Release 能过 ctest。

## 本项目专属坑

### CACHE 变量必须是 STRING

```cmake
# 正确
set(HIBERNATE_CTL_SUPABASE_URL "" CACHE STRING "Supabase 项目 URL")
# 错误：option() 产生 BOOL，-D...=https://xxx 会被折叠成 ON，端点字符串丢失
option(HIBERNATE_CTL_SUPABASE_URL "" "")
```

同理可枚举值用 `set_property(CACHE ... PROPERTY STRINGS ...)` 并手动 `if(NOT ... STREQUAL ...)` 报错（现有 `HIBERNATE_CTL_REMOTE_BACKEND` 就是这么做的）。

### 新增源文件

加到 `HIBERNATE_CTL_SOURCES` 列表，并在注释里说明这个文件属于哪个模块/为什么存在（现有列表逐条带注释，跟随这一风格）。若该文件还要被某个测试链接，同步加到对应测试目标。

### 新增单测

```cmake
add_executable(test_xxx test/test_xxx.cpp)
target_include_directories(test_xxx PRIVATE src)   # 按需加 third_party
add_test(NAME test_xxx COMMAND test_xxx)
```

- 测试目标不链接主程序，只链接它需要的 `.cpp`（纯头文件测试无需链接任何 `.cpp`）。
- `--no-tests=error` 意味着漏写 `add_test` 会被当失败处理；**不要**只 `add_executable` 不注册。
- 测试文件头注释写清「这条断言防的是什么症状」。

### 不要做的事

- 不要引入 `FetchContent` / `find_package` 拉第三方（唯一例外是已 vendored 的 nlohmann 单头）。
- 不要用 `include_directories()` / `link_libraries()` 这类目录级命令改全局状态；用 `target_*`（现有代码已按此写）。
- 不要为"现代化"重构顶层结构；这个文件的价值在于每条注释记录了一个真实踩坑。
- 不要加 sanitizer / C++20 标准 / 动态 CRT 切换，Windows + /MT + MSVC 下不成立。
