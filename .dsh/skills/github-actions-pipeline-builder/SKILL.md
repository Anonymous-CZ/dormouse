---
name: github-actions-pipeline-builder
description: 睡鼠管家（dormouse）的 GitHub Actions 技能。用于修改 .github/workflows 下的 ci.yml（Debug/Release 双配置构建与 ctest）、release.yml（tag 触发打包、版本校验、draft 发布、paired 变体）、cloud.yml（cloud/ 路径过滤、Vue 构建与 Supabase CLI 数据库测试），以及排查发版失败。
---

# GitHub Actions（本项目版）

三条 workflow 各负责一段，改动前先读全，别在错误的那条里加步骤。

## 现状

| 文件 | 触发 | 作用 |
|---|---|---|
| `ci.yml` | `push` / `pull_request` / `workflow_call` | Windows C++ 构建 + ctest，矩阵 Debug/Release |
| `release.yml` | `push` tags `v*` | `needs: verify`（复用 ci.yml）→ 版本校验 → 打包 4 类资产 → 创建 **draft** release |
| `cloud.yml` | 仅 `cloud/**` 与自身改动 | `web`（npm ci + vue-tsc + vite build）、`database`（Supabase CLI + `supabase test db` + 自定义 mjs 流程测试） |

## 本项目专属坑（都踩过）

- **draft 必须手动 Publish**。流水线 `gh release create ... --draft`，draft 对匿名 API 不可见、`/releases/latest` 不返回它，客户端因此看不到新版。改流水线时不要去掉 `--draft`（那是刻意的：打包失败不该产生可见的坏版本）。
- **paired 构建缺 secret 必须硬失败**。`CZBLOG_SUPABASE_URL` / `CZBLOG_SUPABASE_KEY` 缺失时 `throw`，不能降级成离线包——悄悄发出连不上后端的 paired 包比不发更糟。并且要校验这些字面量真的编进了 PE（按 Latin1 读二进制做子串查找）。
- **裸 EXE 有两个变体，别混**。`dormouse.exe` 是离线构建（无升级模块），`dormouse-paired.exe` 才走自动升级通道。
- **自动升级直连 GitHub Releases**（3.29.0 起，不再经 Supabase RPC）：客户端查 `/releases/latest`，按资产名精确匹配 `DORMOUSE_UPDATE_ASSET`（`dormouse-paired.exe`），用 `browser_download_url` 下载并以 `size` + `digest` 校验。所以**资产名不能改**、不能换成 zip（客户端是下载文件改名自替换），**发版也不需要任何登记**。
- **离线产物必须断言不含升级模块**：流水线在离线 exe 里找 `DORMOUSE_UPDATE_REPO` 字面量，找到就失败——否则离线构建会去下载 paired EXE，把纯离线用户悄悄换成带远控的构建。这条断言不要删。
- **版本校验要早**。tag 与 `src/version.h` 不一致时必须在前面几步就失败，不要等到打包末尾（十分钟白跑 + paired 构建浪费）。新增步骤时保持这个顺序。
- **`database` job 的工作目录是 `cloud/`**，不是 `cloud/supabase/`：Supabase CLI 在项目目录找其下的 `supabase/config.toml` 与 `migrations/`。改过两次才对，别再"修正"它。
- **`cloud.yml` 用 paths 过滤**，只在 `cloud/**` 变化时跑；`ci.yml` 不跑云代码，离线构建也不依赖云。给 `ci.yml` 加 `cloud/**` 依赖是错的。

## Windows 步骤约定

- runner 是 `windows-2022`；含 PowerShell 语法的步骤要显式 `shell: pwsh`。
- 使用 `$LASTEXITCODE` 判断原生命令（cmake、gh）成败，PowerShell 不会自动因非零退出码失败。
- 路径用正斜杠或引号包裹，避免含空格的 `build/bin/Release/...` 被拆开。

## 通用最佳实践

- `permissions` 保持最小：默认 `contents: read`，只有需要挂 Release 的 job 才给 `write`。
- 缓存只缓存依赖，不缓存构建产物（`build*/` 已在 `.gitignore`，缓存二进制会掩盖增量构建问题）。
- 密钥只走 `secrets`，绝不写进 yaml、脚本或日志；`gh` 用 `${{ github.token }}` 而非 PAT。
- 矩阵用 `strategy.matrix` 表达（现有 Debug/Release），不要复制粘贴两份 job。
- 需要串行化的长流水线可加 `concurrency` 取消同 ref 的旧运行；改动前确认是否会打断正在进行的发布（**发布 workflow 不要加 cancel-in-progress**）。
- 每条自定义脚本前写一行注释说明「为什么需要这一步」，本项目三条 workflow 都是这个风格，保持它——很多坑一旦没注释，下一个人（或 AI）就会删掉。

## 改完怎么验

1. 语法：确认缩进、`on:` 的引号（`'v*'` 必须带引号，否则被当 YAML 别名）。
2. 版本相关改动：本地跑一遍 `cmake --build ... && ctest`，再核对 `src/version.h` 与 tag 是否符合 `versioning-and-release` 规则。
3. 发布相关改动：走一次 draft 演练，把资产清单（4 个文件 + 2 个 `.sha256`）逐项比对，再删掉演练 release。
