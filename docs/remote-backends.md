# 远控后端契约（第三方适配）

睡鼠管家的远控后端是编译期开关 `DORMOUSE_REMOTE_BACKEND`：仓库自带 `none`（默认，纯离线）与 `supabase`（官方 v2 插件，见 `cloud/`）。**第三方后端由各自仓库实现适配**，本仓库只保留契约，不内置第三方代码。

## 适配器需要实现的行为

客户端侧云控对外的全部接口集中在 `src/gui/cloud_link.h`（配对入口 `pair_from_clipboard`、关闭 `disable`、状态文案 `status_text`、轮询线程 `cloud_worker`）。适配器替换 `cloud_link.cpp` 的实现即可，调用方无需改动：

1. **配对**：读取剪贴板的一次性配对码，用户确认后向服务端认领，取得设备凭据（device_id + device_token）。
2. **轮询**：按设置页的拉取间隔（10s–86400s）向服务端拉取命令；只执行能力白名单内的命令。3.26 起白名单为音量族三条，3.27 起加显示族五条，3.28 起加电源与计划七条，3.31 起加软件族六条（`program_start` / `program_stop` / `program_schedule_upsert` / `program_schedule_delete` / `program_config_upsert` / `program_config_delete`），其余命令一律拒绝并回执 `failed`（分批放开见 `docs/czblog-remote-sync.md`）。
3. **回执**：每条命令无论成败都回执（`succeeded` / `failed` / `unknown` / `expired` / `cancelled`），进程中断后重启只补发回执。
4. **凭据存储**：会话（endpoint / id / token / receipts）用 DPAPI 加密存 `%APPDATA%\dormouse\` 下，卸载远控时删除。
5. **离线语义**：端点未配置时不发起任何网络请求；配对、轮询、退出全程不阻塞 UI 线程。

## 网络层

`src/http_client.h` 提供与后端无关的 RPC 通道（`device_rpc` / `post_rpc_json`）：统一 POST 到 `<endpoint>/rest/v1/rpc/<fn>`，5 秒超时、禁重定向，仅接受 HTTPS。适配器直接调用这些入口即可，无需自己实现 HTTP。

## v1 协议（czblog 旧站）参考

czblog 旧站适配（`register_device` 注册指纹 → `pull_device_commands` 拉取 → `ack_device_command` 回执）在 czblog 仓库实现。旧站 RPC 的服务端契约（25 条命令、字段限制、限流）已记录在[远控协议](remote-protocol.md) 的「旧站调用链」一节，适配时以该文档与旧站迁移 SQL 为准。dormouse 仓库不保留 v1 的客户端死代码，接入方在自己的仓库里按上述行为契约补回相应 RPC 调用。

## czblog 对接状态（2026-12-02）

czblog 不再实现 v1 C++ 适配器，改为在站点侧并行接入 v2：v2 迁移（`cloud/supabase/migrations/202612010001_remote_v2.sql`）原样复制为 czblog 迁移，站点新增 `/hibernate/pairing` 页面，老客户端自动升级停更、Rust 版下线。v1 老客户端与 v2 新客户端各自保留，互不影响。后续维护者不必再按旧描述寻找 czblog 的适配器代码；第三方后端仍按本页「适配器需要实现的行为」接入。
