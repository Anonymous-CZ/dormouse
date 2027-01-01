# 睡鼠管家（dormouse）项目规则（DSH 工作区）

本文件是 DSH 的 workspace instructions（`AGENTS.md`），内容镜像自 `.codebuddy/rules/` 中**当前启用**的规则，供 DSH 会话默认加载：

- `project-baseline.mdc`
- `commit-convention.mdc`
- `versioning-and-release.mdc`

`.codebuddy/rules/local-test-build.mdc` 在 CodeBuddy 中被标记为 `enabled: false`（提交 `4d554e3`「禁用打包功能」），因此未纳入本文件。若将来重新启用，请同步追加到 `AGENTS.md`。

项目技能位于 `.dsh/skills/<name>/SKILL.md`（DSH 发现路径，镜像自 `.codebuddy/skills/`）：`cmake`、`github-actions-pipeline-builder`、`windows-cpp-developer`。修改技能时请同步两份副本。

---

# 项目基线

Windows x64 托盘工具（C++20 + Win32），云控制台是 `cloud/web`（Vue 3 + TS + Vite），后端是 `cloud/supabase`，发布走 GitHub Actions。程序名 `dormouse.exe` / `dormouse-paired.exe`、配置目录 `%APPDATA%\dormouse`、宏与 CMake 选项前缀 `DORMOUSE_`（3.26.0 由 hibernate-ctl 全面改名，首次启动自动整体迁移旧配置目录）。旧名只作为迁移来源出现在代码里，**不要**新增对 hibernate-ctl 的引用，也不要再改动可执行文件名。

## 构建与验证

```powershell
cmake -S . -B build -A x64
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure --no-tests=error
```

CI 矩阵跑 Debug 与 Release 两套（`windows-2022`），**两套都必须能过**；`--no-tests=error` 意味着漏注册测试也会失败。

凡改变了程序行为的改动，做完构建与 ctest 后必须**主动打一份 Release 本地验收包交给用户实测**（不用等用户开口），产物命名与步骤见 `local-test-build` 规则。

## 代码约定

- C++ 标准是 **C++20**（`CMAKE_CXX_STANDARD 20`）。保持现有 C++20 设置，不为单个页面引入 C++23 特性或新的语言运行时依赖。
- MSVC 静态运行时：`CMAKE_MSVC_RUNTIME_LIBRARY` 为 `MultiThreaded$<$<CONFIG:Debug>:Debug>`（Release 是 /MT）。只链接系统库（WinSock2/bcrypt/winhttp/advapi32/powrprof），第三方只有 vendored 的 `third_party/nlohmann/json.hpp`。**新增任何第三方依赖前先确认是否必要**；确需引入时同步更新 `THIRD_PARTY_NOTICES.md`（注明来源、版本、许可证）。
- 可单测的逻辑要放在纯头文件里（如 `display_math.h`、`power_remind.h`、`wake_repeat.h`）：**不 include `<windows.h>`、不碰 COM/DDC 句柄**，这样才能被测试目标独立链接。业务约束与踩坑写在对应模块头注释里，不往 `src/version.h` 堆。
- CMake 缓存变量必须是 `set(... CACHE STRING ...)` 而不是 `option()`：`option()` 会生成 BOOL，把 `-D...=https://...` 折叠成 `ON`，端点字符串丢失。

## 单元测试写法

- 自研 `CHECK(cond, name)` 宏 + `int g_fail` 计数，`main` 返回 `g_fail != 0`。**不要引入 Catch2 / GoogleTest**。
- 一个 `test/test_*.cpp` 对应一个 `add_executable` + `add_test`，逐个 `add_test(NAME x COMMAND test_x)` 注册。新增测试必须在 `CMakeLists.txt` 里注册，否则 CI 视为无测试。
- 测试文件的头注释要写清「这条断言防的是什么症状」，因为很多错误在离屏截图和无硬件机器上根本看不出来。

## 远控契约同步范围（改一处等于改五处）

改动任何远控命令、字段或权限时，必须同时改：
1. 客户端：`src/`（`cloud_poll_config.*`、`device_auth.*` 及相关命令处理）
2. 数据库与测试：`cloud/supabase/`（migrations + `tests/*.mjs`）
3. 网页：`cloud/web/`
4. 协议文档：`docs/remote-protocol.md`
5. 跨仓库对接表：`docs/czblog-remote-sync.md`（v2 分批放开的版本表与上线顺序）

能力**按版本分批放开**（3.26 音量族 → 3.27 显示族 → 3.28 电源与计划 → 3.29 软件计划 → 3.30 危险操作），分批表以 `docs/czblog-remote-sync.md` 为准。不要提前放开下一批、不要恢复从未发出去的 `shutdown`、也不要把 v1 客户端做回来；已配对且只同意过音量的设备升级后不会自动获得更高危能力（新能力须本机单独打开）。

## 默认离线

默认构建 `DORMOUSE_REMOTE_BACKEND=none`，不编译任何云端代码。任何云端代码都必须放在 `supabase` 后端分支内，不能让离线构建依赖它。

---

# 提交约定

## 格式

`<type>: <中文一句话>`

- 描述用中文，一句话说清「做了什么」，不写废话、不加 emoji、句末不加句号。
- 首行控制在约 50 个字符内；确需展开时空一行写正文，正文说明**为什么**（现象、成因、取舍），不复述 diff。
- 已有提交全部是这个形态（`fix: 修复版本号注释顺序…`、`chore: cloud/web 增加 .env.example 模板`、`release: 3.25.2（…）`），保持一致。

## type 取值

| type | 用途 |
|---|---|
| `feat` | 新增功能或行为变更 |
| `fix` | 修复缺陷 |
| `refactor` | 不改变行为的结构调整（拆模块、改名） |
| `chore` | 构建、依赖、配置、脚手架 |
| `docs` | 只改文档 |
| `test` | 只改测试 |
| `release` | 版本号提升与发版准备（首行 `release: <版本号>（要点）`） |

## 强制项

- **DCO**：`git commit -s`，提交信息末尾必须带 `Signed-off-by`（`CONTRIBUTING.md` 的入仓条件，不允许省略）。
- **必须携带版本号修改**：`feat` / `fix` / `refactor` 这类会改变用户可见行为的提交，要在同一个提交里改 `src/version.h`（提版本号 + 按机器可解析格式追写条目，细则见 `versioning-and-release`）。纯 `docs` / 纯 CI 配置 / 纯测试断言修正可以不动版本号。
- 相关文档、测试要与功能改动在**同一次提交**内保持自洽，不要留「下个提交补」。
- 改远控契约时，客户端 / 数据库测试 / 网页 / `docs/remote-protocol.md` / `docs/czblog-remote-sync.md` 同一次提交内同步（见 `project-baseline` 规则）。
- 不要为了「看起来干净」把一次逻辑改动拆成多个空提交；也不要反把无关改动混进同一次提交。

## AI 的提交权限

- **允许**：`git add` + `git commit -s`（即「暂存提交」），做完一个自洽的改动单元后可以直接提交，不必每次先问。
- **不允许**：`git push`、打 tag、创建/发布 Release、改 git 配置、`reset --hard`、`commit --amend` 别人的提交。这些仍然需要用户明确要求。
- 提交前必须自查：`src/version.h` 是否已按规则处理、Debug/Release 是否都能构建并过 ctest、有没有把 `build*/` 或 `node_modules/` 误加进来。
- 提交信息里不要写「由 AI 生成」之类的元信息，保持与历史提交同款简短语。

---

# 版本号与发版

## 版本号只有一处定义

`src/version.h` 的 `DORMOUSE_VERSION` 是唯一来源，**必须写具体三段号**（具体值以该文件为准，规则里不要写死）。程序版本、tag、资产文件名三者必须完全一致。宏与 CMake 选项前缀已统一为 `DORMOUSE_`（不再有 `HIBERNATE_CTL_`）。

## 提交必须携带版本号修改

- **涉及行为的改动（`feat` / `fix` / `refactor`）必须在同一个提交里改 `src/version.h`**：提 `DORMOUSE_VERSION` + 往该 MINOR 的 `X.Y.x` 条目里补一句（该 MINOR 的 `X.Y.x` 条目不存在时才新建，见下）。不要留「下个提交补」。
- 唯一例外：纯文档（`docs`）、纯 CI 配置、纯测试断言修正，可以不动版本号——历史先例是 `chore: 添加项目规则文档…`、`fix: database job 工作目录改为 cloud/`。
- 判断标准是「用户拿到新版本后行为会不会变」：会变就必须改版本号。

## 版本条目的书写格式是机器契约

`CMakeLists.txt` 会解析 `version.h` 头部的注释来生成应用内「更新历史」（`HC_HISTORY_VERSIONS` / `HC_HISTORY_TEXTS`），格式错了直接 `FATAL_ERROR` 构建失败，不是文风问题。规则：

- 一条记录：`// <x.y.z>  <说明>` —— `//` + 一个半角空格 + 版本号 + 空格 + 说明。
- **从旧到新排列**（最新的在最下面；CMake 倒序生成，界面第 0 条即最新）。不要插在中间或倒序。
- 续行必须缩进：`//        补充说明…`，会被用空格接到同一条记录末尾。
- **说明里禁止半角分号 `;`**（CMake 列表分隔符会劈开记录，构建直接失败）——中文分隔用全角「；」。
- 第一条记录之前的文件头注释（那段书写约定说明）一律忽略；遇到非注释行（`#pragma once`）立即结束。
- 想改这套书写格式，必须**同步改 `CMakeLists.txt` 里的解析逻辑**，否则更新历史界面会缺条目。

## 三段号怎么定（按改动性质，不按改动大小）

| 改动性质 | `DORMOUSE_VERSION` | `version.h` 条目 |
|---|---|---|
| 修缺陷、收窄校验、纠偏行为、开关行为调整、顺带补齐的少量能力 | **PATCH +1**（3.31.1 → 3.31.2） | 并入该 MINOR 的 **`3.31.x`** 一条，**不单开** |
| 独立成块、需要单独宣传的新功能 / 新页面 / 一整族新命令 | **MINOR +1，PATCH 归零**（→ 3.32.0） | 新增 `3.32.0` 一条 |
| 架构级重写、不兼容变更 | **MAJOR +1，后两段归零**（→ 4.0.0） | 新增 `4.0.0` 一条 |

判据一句话：**行为变了就必须提版本号；但"提了版本号"不等于"version.h 里要多一条记录"。**

## 内容尺度（version.h 只记简单的）

- 每个条目 **1~3 行**，只写「用户能看到什么变化」，一句话级别。
- **同一 MINOR 内的所有 PATCH 改动合并成一条 `X.Y.x`**：修复、收窄、开关调整都往这条里补一句话，**不逐条列明细**。分开写 `3.31.1`、`3.31.2` 各一条是错的。
- 条目里**不允许出现具体 PATCH 号**（`3.31.1`、`3.31.2` 这类），该 MINOR 统一用 `3.31.x`；具体三段号只在 `DORMOUSE_VERSION` 和 tag 上出现。
- `X.Y.x` 的位置：在该 MINOR 的 `X.Y.0` 之后、下一个 MINOR 之前（顺序仍是旧→新）。
- 成因、踩坑、约束**不写进 version.h**，写进对应模块头文件注释（`wake_repeat.h` 的重复语义、`gui/edit_fields.h` 的子控件契约）。文件头已说明：历史注释曾累积到上百行，反而没人读。
- 历史条目（`3.18.x`、`3.20.x`、`3.23.x` 等）保持不动；新增的一律按上面的规则写 `X.Y.x`。

## tag 规则

- 格式严格为 `v<三段版本号>`（如 `v3.29.0`），与 `DORMOUSE_VERSION` 逐字符一致。
- tag 必须指向**已经改了版本号**的那个提交。`release.yml` 第一步就校验 tag 与产物版本；不一致会直接失败。
- 打错 tag 的修法是：改 `version.h` → 提交 → **删除该 tag 重新打**，不要在 tag 上补丁式修改。

## 发布流水线产出

tag 推送触发 `release.yml`：先复用 `ci.yml` 验证 Debug/Release，再打包出 4 类资产。

| 资产 | 构建 | 约束 |
|---|---|---|
| `dormouse-<v>-windows-x64.zip` + `.sha256` | 默认离线 | 只含 exe、LICENSE、THIRD_PARTY_NOTICES、README |
| `dormouse-<v>-windows-x64-paired.zip` + `.sha256` | `DORMOUSE_REMOTE_BACKEND=supabase` | 端点/密钥编译期写入 czblog 实例 |
| `dormouse.exe` | 离线 | 固定名裸 EXE，**不含升级模块**，不能当升级通道 |
| `dormouse-paired.exe` | 远控 | 内置自动升级通道，与 paired zip 内 exe 相同 |

**发布后必须手动点 Publish release**：流水线创建的是 draft，`/releases/latest` 不会返回 draft，客户端因此看不到新版。

流水线里已有两条断言，不要削弱：
1. paired 产物必须含 Supabase 端点/密钥字面量 + 升级仓库字面量 `DORMOUSE_UPDATE_REPO`。
2. **离线产物里绝不能出现升级仓库字面量**——否则离线构建会获得升级模块，把纯离线用户悄悄换成带远控的 paired 构建。

## 发布正文（Release notes）要写清楚变更

**每次发版都必须给 Release 正文写清楚的变更说明，不能只留 GitHub 自动生成的「Full Changelog」链接。** `release.yml` 只跑 `gh release create --generate-notes`，正文里除了 compare 链接没有任何用户可读内容；发布前后要用 `gh release edit <tag> --notes-file <file>` 把正文补全。

格式参考往期正式版（`v3.43.0` / `v3.42.5`）：

- 首行 `## <三段版本号>`；下一行 `相对上个正式版 v<上一版本> 的全部变更：`。「上一版本」是上一个**正式发布**的 Release（以用户能看到的上一条为准；被删掉的版本要跳过，按实际用户可见的增量写）。
- 按主题用 `### 分组标题` 分块，每块下用 `- ` 逐条列出**用户可见**的变化（新增 / 修复 / 行为调整），一句一条、写清影响，不要只抄一行 commit 标题。
- 正文末尾附 `**Full Changelog**: https://github.com/<owner>/<name>/compare/v<上一版本>...v<本版本>`。

## 自动升级（3.29.0 起直连 GitHub Releases）

- 客户端直接查 `https://api.github.com/repos/<owner>/<name>/releases/latest`（匿名，配额 60 次/小时/IP），从 `assets` 里**按文件名精确挑** `DORMOUSE_UPDATE_ASSET`（默认 `dormouse-paired.exe`），用 `browser_download_url` 下载，再用 `size` 与 `digest`（sha256）校验。匹配不到就报错，不会退化成挑别的 EXE。
- **发版无需任何登记**：Release 一 Publish，客户端下次检查即可感知。不要再提「czblog 侧登记 `legacy_download_url`」——那是 3.29.0 之前经 Supabase RPC 下发的旧机制。
- 客户端缓存 ETag，版本没变时走 `304 Not Modified`，304 不消耗配额，因此 24 小时一次的检查几乎零成本。
- 编译期开关 `DORMOUSE_UPDATE_REPO` / `DORMOUSE_UPDATE_ASSET`，**留空仓库即关闭内置自动升级**；`updater::enabled()` 还额外要求远控变体（离线构建两条都不满足）。
- 客户端自升级是「下载文件直接改名自替换」：把 `.zip` 当资产会导致自毁，所以资产名必须保持裸 EXE。
- 代价（刻意接受）：失去「后台停用某条发布记录」的紧急撤回能力，撤回只能删 Release（tag 仍在）。
