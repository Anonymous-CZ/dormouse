# cloud/ —— 官方 Supabase 远控插件（可选）

睡鼠管家的远控是**可选插件**：默认构建（`DORMOUSE_REMOTE_BACKEND=none`）不含任何云端代码，纯本地运行。本目录是官方 Supabase v2 方案，其他后端（如 czblog 旧站 v1 协议）由各自仓库实现适配。

## 组成

- `cloud/supabase/`：自包含的 v2 数据库（RLS 隔离的配对/设备/命令表 + 8 个 RPC），`supabase start` / `supabase test db` 可直接验证。
- `cloud/web/`：属主控制台（登录 → 设备列表 → 一次性配对码 → 音量族 / 显示族 / 电源族 / 软件族 / 危险操作命令 → 撤销），构建期注入 `VITE_SUPABASE_URL` / `VITE_SUPABASE_KEY`。

## 启用方式

```powershell
cmake -S . -B build-paired -A x64 `
  -DDORMOUSE_REMOTE_BACKEND=supabase `
  "-DDORMOUSE_SUPABASE_URL=https://<项目>.supabase.co" `
  "-DDORMOUSE_SUPABASE_KEY=<publishable key>"
cmake --build build-paired --config Release
```

自建实例的完整步骤（迁移顺序、网页部署、配对验收、旧设备迁移）见[自建远控说明](../docs/self-hosting.md)；RPC 契约与能力白名单见[远控协议](../docs/remote-protocol.md)；接入第三方 v1 后端的契约见[远控后端](../docs/remote-backends.md)。
