# czblog 远控对接说明（v2 分批放开）

本文件是交给 czblog 仓库的对接契约：睡鼠管家（dormouse）把 v2 远控从「只允许 `volume_set`」逐版本恢复到 3.24.0 实际执行过的 24 条命令。czblog 侧需同步追加迁移、复制上游迁移、放行命令、在配对页加面板，并保证**先迁库、再发 paired 程序**。

## 3.26.0 改名同步（客户端侧）

睡鼠管家自 3.26.0 起把 `hibernate-ctl` 全面改为 `dormouse`，czblog 侧对应改动：

| 项 | 旧 | 新 | czblog 要做的 |
|---|---|---|---|
| paired 产物 | `hibernate-ctl-paired.exe` | `dormouse-paired.exe` | 发版登记的 `legacy_download_url` 改指新文件名的 Release 直链；**老通道在 3.26 发布后断档一次**，需与新 exe 同批上线 |
| 离线产物 | `hibernate-ctl.exe` | `dormouse.exe` | 站点下载页同步改名 |
| 客户端配置目录 | `%APPDATA%\hibernate-ctl\` | `%APPDATA%\dormouse\` | 无需动作：客户端首次启动自动整体迁移旧目录（旧目录保留） |
| 单实例锁 | `Local\hibernate-ctl.instance.v1` | `Local\dormouse.instance.v1` | 无需动作；升级切换瞬间新旧两进程可短暂并存，属预期 |

改名与 3.26 音量族、结果字段**同版本发布**，不要拆开：改名后的第一个 paired 包必须同时含音量族三条能力与自动升级通道。

## 版本与上线顺序

每一版硬顺序：**先在 czblog 应用该版迁移 → 再发布同版本 `dormouse-paired.exe` → 最后把 `legacy_download_url` 指向该裸 exe**。先发程序、后迁库时，新客户端上报的能力会被旧的 `check_caps` 拒绝，音量轮询也会停。

| 版本 | 新增命令 | czblog 要同时做的事 |
|---|---|---|
| 3.26.0 | `volume_step`、`volume_mute`（`volume_set` 已有）；回执结果字段 | 追加迁移；配对页增加步进和静音；`src/api/dormouse.ts` 放行音量族 |
| 3.27.0 | `monitor_off`、`monitor_on`、`set_brightness`、`get_brightness`、`diagnose_power` | 显示面板；无对应能力时不显示 |
| 3.28.0 | `hibernate`、`sleep`、`wake`、`schedule_create`、`schedule_cancel`、`status_refresh`、`set_wake_keep_awake` | 电源与计划面板 |
| 3.29.0 | （无新命令；补全 3.28 电源族负载解析：wake / schedule 完整字段与 SchedulerApp 交互） | 无需动作，负载解析补全 |
| 3.31.0 | `program_start`、`program_stop`、`program_schedule_upsert`、`program_schedule_delete`、`program_config_upsert`、`program_config_delete` | 软件面板；计划命令只带 `program_id` + `trigger`，配置命令只带 `program_id` + `config_revision`，时间与配置字段留在本机 |
| 3.31.2 | `set_thermal_guard`、`kill_process`、`set_input_lock` | 单独的危险操作面板，文案写明后果；面板在设备未上报对应能力时应显示不可用 |

已配对、只同意过音量的设备，升级后不会自动获得电源、软件、结束进程或键鼠锁定。**不恢复从未发出去的 `shutdown`，也不把 v1 客户端做回来**。

### 发版登记必须保住旧客户端的升级通道

3.29.0 起客户端直连 GitHub Releases，登记只写 `asset_url`（离线 zip）就够新客户端用。但 **3.28.0 及更早的客户端仍走 `get_latest_release('cpp')`**，该函数只返回 `download_url` 非空、`https`、且不以 `.zip` 结尾的最新记录：登记时把 `download_url` 覆盖成 `null`，旧客户端就会永远显示「已是最新版本」。

- 站点迁移 `202612050001_dormouse_releases_keep_legacy_url`（**只加在 czblog 仓库，已应用于站点**）把 `admin_upsert_dormouse_release` 改成：未提供的 `download_url` / `file_size` / `asset_*` **保留原值**；最终仍为空时，从 `asset_url` 派生同一条 release 的 `dormouse-paired.exe` 直链。
- 该迁移**不要**放进本仓库的 `cloud/supabase/migrations/`：本地 `supabase start` 会从零建库，`dormouse_releases` 属于 czblog 的 schema，函数签名里的 `RETURNS public.dormouse_releases` 在创建时就会报 `type "public.dormouse_releases" does not exist (42704)`，整条 Cloud plugin 流水线在 `supabase start` 就挂掉（3.31.2 发版时实际踩到）。
- 只要还可能有旧客户端在线，发布记录里就不要手写成 zip 地址（函数会拒绝 `.zip`），也不要把 `download_url` 手工清空。

## 24 条命令全量对照

回执只有 `succeeded`、`failed`、`unknown`、`expired` 四种。旧网页的 `scheduled`、`accepted`、`ok` 不能写入 v2 回执：倒计时已经开始、结束进程已经受理，记为 `succeeded`，细节放进结果；找不到计划、没有显示器、音量设备不可用，记为 `failed`，用结果里的简短原因区分。

| 命令 | 负载（JSON 对象） | 回执语义 |
|---|---|---|
| `volume_set` | `level` 0–100 整数 | 设置主音量 |
| `volume_step` | `delta` −100–100 整数 | 增减主音量 |
| `volume_mute` | `mute` 可选布尔 | 指定静音状态；缺省则切换 |
| `monitor_off` | 空对象 | 关闭显示器 |
| `monitor_on` | 空对象 | 打开显示器 |
| `set_brightness` | `level` 0–100 整数，可选 `monitorIndex` −1–31 | 设置亮度并回传显示器列表 |
| `get_brightness` | 空对象 | 回传显示器列表，无显示器回 `failed` |
| `diagnose_power` | 空对象 | 回传 `idle_ms`、`requests` 和诊断状态 |
| `hibernate` | 空对象 | 进入可取消的 10 秒休眠倒计时，回 `succeeded` |
| `sleep` | 空对象 | 进入可取消的 10 秒睡眠倒计时，回 `succeeded` |
| `wake` | 客户端读 `at` 或 `countdownSec` 等 | 创建唤醒定时器，回 `succeeded` 和计划 ID |
| `schedule_create` | 动作和定时参数 | 校验动作和时间，登记计划并返回 ID |
| `schedule_cancel` | `id` | 按单条 ID 撤销；找不到回 `failed` |
| `status_refresh` | 空对象 | 回 `succeeded`；快照通过上报链路读取 |
| `program_start` | `program_id` | 按已配置的软件 ID 请求启动 |
| `program_stop` | `program_id` | 按已配置的软件 ID 请求停止 |
| `program_schedule_upsert` | 仅 `program_id` + `trigger`（`once`、`daily`、`weekly`） | 新建或更新软件计划；时间与重复细节由本机计划页维护 |
| `program_schedule_delete` | `schedule_id` | 删除指定软件计划 |
| `program_config_upsert` | 仅 `program_id` + `config_revision` | 校验并写入软件配置 |
| `program_config_delete` | `program_id`、`config_revision` | 校验并删除软件配置 |
| `set_wake_keep_awake` | `minutes` 0–720 整数 | 修改后续唤醒的保持清醒时长，0 为关闭 |
| `set_thermal_guard` | 必需 `enabled`，可选温度、风扇阈值、动作和提醒等字段 | 更新高温保护设置 |
| `kill_process` | 必需 `pid` 和 `expected_name`，禁止 PID 0、4 | 核对进程名，异步受理回 `succeeded`；最终操作结果在本机产生 |
| `set_input_lock` | `mouse`、`keyboard` 至少一个布尔值；可选整数 `minutes` 1–120 | 两者均为假时解除；其余请求按时长启用，回传实际状态和剩余时间 |

## 能力白名单与回执结果

- 能力继续用命令名本身。`check_caps` 从「只能是空或恰好 `volume_set`」改成「每一项都在当期白名单内、去重、按固定顺序保存」。PostgreSQL 数组比较认顺序，客户端和数据库用同一顺序，避免每次轮询都把能力重写一遍并取消在途命令。
- `ack_command_v2` 增加可选结果参数（默认空，3.25 客户端不传仍能回执）；`list_commands_v2` 把结果一并返回。结果限制在 4KB 以内。
- 入队后 60 秒截止，所以休眠命令在倒计时开始时就回执，不等到真正睡眠。超时、租约、每机 10 条在途、一分钟 30 条的限制不变。

## 负载规则（czblog 与 dormouse 共用同一套校验）

- 空对象命令不允许额外字段。
- `program_schedule_upsert` 的负载只允许 `program_id` + `trigger`（`once`、`daily`、`weekly`）；`label`、时间字段、`weekdays` 等一律判 `invalid payload`。
- `program_config_upsert` 的负载只允许 `program_id` + `config_revision`；`name`、`executable_path` 等配置字段不随本命令下发。
- `kill_process` 禁止 PID 0 和 4，且必须带期望进程名。
- 输入锁至少要有鼠标或键盘之一；两者都为假表示解除。
- 软件配置仍校验 `config_revision`，避免网页用旧配置覆盖本机刚改过的项。
- 轮询每次仍只取一条命令，不做额外请求。结果只存小对象，不回传进程列表或截图。

## czblog 要改的文件与上游迁移

| czblog 文件 | 改动 |
|---|---|
| 新迁移副本，文件名晚于 `202612020002`，内容与 dormouse 追加迁移一致，并写上上游提交号 | 追加迁移 |
| `src/api/dormouse.ts` | 能力类型从「只有 `volume_set`」放宽到当期白名单；命令结果类型从只有 `level` 扩展到各命令回读内容 |
| `src/view/hibernate/pairing/index.vue` | 按能力显示面板；危险项默认不勾、文案写明后果 |
| `src/api/devices.ts` 与旧设备页 | **不改**，继续走旧 RPC |
| 发版登记 | `legacy_download_url` 指向同版本 `dormouse-paired.exe` |

## 禁止修改的文件

- `cloud/supabase/migrations/202612010001_remote_v2.sql`（已上线，不改）。
- czblog 侧 `supabase/migrations/202612020002_dormouse_remote_v2.sql`（原样复制，不改）。
- czblog 不改 v1。新命令只加在 `src/api/dormouse.ts` 和配对页。
- 资产命名里的 `-paired` 不能改，站点登记流水线靠它区分离线包。

## 发版顺序图

```mermaid
flowchart LR
  migration[追加迁移]
  exe[发布 paired 程序]
  page[配对页只显示已授权命令]
  upgrade[登记裸 exe 升级地址]
  migration --> exe
  migration --> page
  exe --> upgrade
```

## 日志与隐私

日志不记录配对码、device token 和命令全文。凭据仍用 DPAPI 写到现有 `dormouse-remote-v2.dpapi`，新增的是授权列表，不换文件，避免已配对用户被迫重新配对。
