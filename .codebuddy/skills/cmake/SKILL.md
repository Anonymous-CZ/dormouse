---
name: cmake
description: 睡鼠管家（dormouse）的 CMake 构建技能。用于修改根目录 CMakeLists.txt（新增源文件、新增单测目标、调整编译选项、增删 CACHE 变量）、排查 cmake 配置或链接错误、以及处理 Debug/Release 双配置与 MSVC 静态运行时问题。
---

# CMake（本项目版）

本项目是**单文件顶层 `CMakeLists.txt`** + 多配置 Visual Studio 生成器，不是 target-first 的多库工程。改动前先看清现有写法，跟随它，不要引入一套新风格。

## 事实基线

- `cmake_minimum_required(VERSION 3.21)`，`project(dormouse CXX)`，`include(CTest)`。
- `CMAKE_CXX_STANDARD 20` + `CMAKE_CXX_STANDARD_REQUIRED ON`。
- `CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"`（Release /MT）。
- 唯一产物目标 `dormouse`，源文件来自 `DORMOUSE_SOURCES` 列表。
- 约 50 个测试目标（当前 `test/` 下 49 个 `.cpp`），每个 `add_executable(test_xxx test/test_xxx.cpp)` + `add_test(...)`。
- 依赖只有系统库（WinSock2、bcrypt、winhttp、advapi32、powrprof）与 `third_party/nlohmann/json.hpp`。
- `app.rc` 不再手写：配置期从 `src/version.h` 解析 `DORMOUSE_VERSION` 后 `configure_file` 生成（历史 bug：手写版本号没跟着走，发出去的 3.7.0 产物属性里仍显示 3.5.0）。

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
set(DORMOUSE_SUPABASE_URL "" CACHE STRING "Supabase 项目 URL")
# 错误：option() 产生 BOOL，-D...=https://xxx 会被折叠成 ON，端点字符串丢失
option(DORMOUSE_SUPABASE_URL "" "")
```

同理可枚举值用 `set_property(CACHE ... PROPERTY STRINGS ...)` 并手动 `if(NOT ... STREQUAL ...)` 报错（现有 `DORMOUSE_REMOTE_BACKEND` 就是这么做的）。

### 新增源文件

加到 `DORMOUSE_SOURCES` 列表，并在注释里说明这个文件属于哪个模块/为什么存在（现有列表逐条带注释，跟随这一风格）。若该文件还要被某个测试链接，同步加到对应测试目标。

### 新增单测

```cmake
add_executable(test_xxx test/test_xxx.cpp)
target_include_directories(test_xxx PRIVATE src)   # 按需加 third_party
add_test(NAME test_xxx COMMAND test_xxx)
```

- 测试目标不链接主程序，只链接它需要的 `.cpp`（纯头文件测试无需链接任何 `.cpp`）。
- `--no-tests=error` 意味着漏写 `add_test` 会被当失败处理；**不要**只 `add_executable` 不注册。
- 测试文件头注释写清「这条断言防的是什么症状」。

### 版本号与更新历史由这里解析 version.h

`CMakeLists.txt` 会读 `src/version.h` 的头部注释，生成应用内「更新历史」（`HC_HISTORY_VERSIONS` / `HC_HISTORY_TEXTS`，最终编进 exe）。两个易错点：

- 用 `file(READ)` + 手动按 `\n` 切行，**不要改回 `file(STRINGS)`**：它把无 BOM 的 UTF-8 文件按本地代码页解释，实测中文整段丢失、一行被拆成一串空行，且不同 CMake 版本行为还不一致。
- 解析正则 `^// ([0-9][^ ]*) +(.+)$`、续行规则、遇到非注释行即结束，全部都写在 `CMakeLists.txt` 的注释里。**改 `version.h` 的书写格式必须同步改这段解析**；条目说明里含半角 `;` 会 `FATAL_ERROR`（CMake 列表分隔符）。

### 不要做的事

- 不要引入 `FetchContent` / `find_package` 拉第三方（唯一例外是已 vendored 的 nlohmann 单头）。
- 不要用 `include_directories()` / `link_libraries()` 这类目录级命令改全局状态；用 `target_*`（现有代码已按此写）。
- 不要为"现代化"重构顶层结构；这个文件的价值在于每条注释记录了一个真实踩坑。
- 不要为单个页面引入 C++23 特性、sanitizer 或动态 CRT 切换，Windows + /MT + MSVC 下不成立。
