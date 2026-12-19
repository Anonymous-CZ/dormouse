# Dormouse 远控协议

## 迁移基线

2026-12-01 核对源仓 `czblog-vue-app`，本地 `main` 跟踪 `origin/main`，HEAD 为 `ee167d552539978540897e92b8fb32f0d69a2e47`。`dormouse/cpp` 与 `public/downloads/dormouse.exe` 在此次 Git 状态检查中均无待提交变化。初查时目标目录尚未建立 Git 工作树，目标远端地址和默认分支待确认。下列路径及行号均指向上述源提交。

| 本机旧版样本（相对源仓） | 字节数 | PE 文件版本 | 产品版本 | SHA-256 |
|---|---:|---|---|---|
| `dormouse/cpp/build/bin/Release/dormouse.exe` | 2,069,504 | `3.24.0` 的四段 PE 版本（末段 `0`） | `3.24.0` | `AC2912683D5E494563F2F00CB320817CC8B2D945D498AE3D0DC37AE73D08D1E9` |
| `public/downloads/dormouse.exe` | 2,069,504 | `3.24.0` 的四段 PE 版本（末段 `0`） | `3.24.0` | `AC2912683D5E494563F2F00CB320817CC8B2D945D498AE3D0DC37AE73D08D1E9` |

两份本地样本字节一致。源 HEAD 是最近一次修改下载样本的提交。生成该 EXE 的编译提交**来源待证**，线上当前实际响应的文件也待独立比对。

## 独立服务 v2 接口约定

下表依据独立仓库的 `cloud/supabase/migrations/202612010001_remote_v2.sql` 与追加迁移。旧站的 25 条命令用于迁移核对。v2 首发授权能力为 `volume_set`，3.26 起放宽到音量族三条，3.27 起加显示族五条，3.28 起加电源与计划七条，3.31 起加软件族六条，3.31.2 起加危险操作三条（`set_thermal_guard` / `kill_process` / `set_input_lock`），24 条命令全部放开（见 `docs/czblog-remote-sync.md`）。文档核对时尚未取得真实设备端到端验证结果。

| 调用方 | RPC 与参数 | 返回值 / 约定 |
|---|---|---|
| 已登录属主 | `create_pairing_v2(p_label)` | `{pairing_token, expires_at}`；配对码为 64 个小写十六进制字符，10 分钟有效 |
| 设备 | `claim_pairing_v2(p_pairing_token, p_capabilities)` | `{device_id, device_token}`；能力参数默认空数组，本机确认后可传 `["volume_set"]` |
| 已登录属主 | `list_devices_v2()` | 返回设备数组，每项包含 `device_id, label, capabilities, paired_at, revoked_at` |
| 已登录属主 | `revoke_device_v2(p_device_id)` | 布尔值 |
| 已登录属主 | `send_command_v2(p_device_id, p_request_id, p_command, p_payload)` | `{command_id, status}` |
| 设备 | `poll_command_v2(p_device_id, p_device_token, p_capabilities)` | 无命令时返回 `null`；有命令时返回 `{command_id, command, payload, expires_at}`。能力参数默认 `NULL`，设备可显式传空数组关闭能力 |
| 设备 | `ack_command_v2(p_device_id, p_device_token, p_command_id, p_status[, p_result])` | `{command_id, status, result}`；接受 `succeeded`、`failed`、`unknown`、`expired`。`p_result` 可选（默认空，3.25 客户端不传仍能回执），小对象 ≤4KB |
| 已登录属主 | `list_commands_v2(p_device_id)` | 返回命令数组，每项包含 `command_id, request_id, command, payload, status, result, created_at, expires_at` |

### 入队、交付与回执

- `volume_set` 的负载只含 `level`，取 0–100 的整数。同一设备上使用相同 `request_id` 和负载重试会返回已有命令；换用不同负载会产生冲突。每台设备最多有 10 条 `queued` 或 `delivered` 的在途命令，滚动一分钟内最多新建 30 条。
- 服务端从入队起设 60 秒截止时间，时间字段采用 RFC 3339 UTC 表示。轮询优先领取最早一条合格命令，将其记为 `delivered`。领取租期为 20 秒，最晚止于命令截止时间。队首租期内轮询返回 `null`；租期结束且仍在截止时间内时可再次收到相同 `command_id`。
- 到达截止时间时，仍在队列中、从未交付的命令记为 `expired`。已交付而结果未明的命令记为 `unknown`。撤销设备或移除相关能力时仍在队列中的命令转为 `cancelled`，已交付的转为 `unknown`。`expired` 仅表示已确认命令未执行。
- 设备可用四种回执报告结果：`succeeded` 表示执行成功，`failed` 表示执行失败，`unknown` 表示执行结果不明，`expired` 表示设备确认超时且未执行。有效设备凭据可通过迟到回执澄清 `unknown`。撤销设备会使其凭据失效。已记录的 `succeeded`、`failed` 遇到不同结果会报告冲突；已记录的 `expired`、`cancelled` 保留原值。

## 旧站调用链

网页用户登录后，通过 `send_device_command(p_device_id, p_command, p_payload)` 入队，并用 `list_device_commands` 读取队列及回执。客户端以设备身份调用 `register_device`、`report_device_status`、`pull_device_commands`、`ack_device_command`。`src/api/devices.ts` 第 198–225 行声明 25 个命令。SQL 表约束和入队函数的白名单均包含这 25 个命令，C++ 分派器有其中 24 个处理分支。

SQL 基线为 czblog 旧站的 `20261102080606_input_lock_command.sql`（该迁移属旧站，不在本仓库 `cloud/supabase/` 内）。第 97–100 行统一要求 JSON 对象，规范化 JSONB 文本长度最多 2048 个字符。第 301–346 行按命令限制可用字段、检查属主及已认领状态、拒绝同设备 5 秒内重复的命令和相同负载、限制每台设备待处理数为 10，并按 IP 限制每秒一条。调用权限授予 `authenticated`。表中的“通用”表示该迁移仅使用通用对象检查，具体字段仍由客户端解析。

### 逐命令对照

网页列的 `设备页` 指 `src/view/hibernate/devices/index.vue`，同目录组件省略前缀。`管理页` 指 `src/view/admin/pages/devices/control.vue`。SQL 和 C++ 两列中的数字分别为上述迁移及 `dormouse/cpp/src/gui/cloud_link.cpp` 的行号。网页列区分实际发送入口与仅用于回显或类型声明的位置。

| 命令 | 旧网页入口（行号） | SQL 入队负载 | C++ 3.24.0 行为（行号） |
|---|---|---|---|
| `hibernate` | 设备页 174 | 通用；网页发 `{}` | 311，进入可取消的 10 秒休眠倒计时，回 `scheduled` |
| `sleep` | 设备页 183 | 通用；网页发 `{}` | 311，进入可取消的 10 秒睡眠倒计时，回 `scheduled` |
| `wake` | 管理页 620；普通设备页通过 `schedule_create` 创建唤醒计划 | 通用；客户端读 `at` 或 `countdownSec` 等 | 319，创建唤醒定时器，成功回 `ok` 和计划 ID |
| `schedule_create` | 设备页 1248 | 通用；网页发送动作和定时参数 | 436，校验动作和时间，登记计划并返回 ID |
| `schedule_cancel` | 设备页 1395 | 通用；网页发送 `id` | 472，按单条 ID 撤销，回 `ok` 或 `not_found` |
| `status_refresh` | 设备页 190 | 通用；网页发 `{}` | 477，回 `ok`；快照通过上报链路读取 |
| `shutdown` | 设备页 964 有历史标签，未找到发送按钮 | 通用 | 781，落入 `unknown_command` |
| `program_start` | 设备页 1342 | 250，`program_id` | 479，按已配置的软件 ID 请求启动 |
| `program_stop` | 设备页 1343 | 250，`program_id` | 479，按已配置的软件 ID 请求停止 |
| `program_schedule_upsert` | 设备页 1385 | 260，仅 `program_id` + `trigger`（`once`、`daily`、`weekly`） | 601，新建或更新软件计划；时间字段与重复细节由本机计划页维护，网页与客户端多带任何键都会被判 `invalid payload` |
| `program_schedule_delete` | 设备页 968 有历史标签，未找到直接发送按钮 | 255，`schedule_id` | 577，删除指定软件计划 |
| `program_config_upsert` | 设备页 1359 | 280，仅 `program_id` + `config_revision` | 489，校验并写入软件配置；`name`、`executable_path` 等配置字段不随本命令下发 |
| `program_config_delete` | 设备页 1367 | 280，`program_id`、`config_revision` | 546，校验并删除软件配置 |
| `volume_set` | `VolumePanel.vue` 182 | 102，`level` 0–100 | 640，设置主音量，回 `ok` 或 `unavailable` |
| `volume_step` | `VolumePanel.vue` 70、77 | 111，`delta` −100 至 100 | 640，增减主音量 |
| `volume_mute` | `VolumePanel.vue` 84 | 120，`mute` 为可选布尔值 | 640，指定静音状态；缺省则切换 |
| `monitor_off` | `DisplayPanel.vue` 31 | 141，空对象 | 654，关闭显示器，回 `ok` 或 `failed` |
| `monitor_on` | `DisplayPanel.vue` 37 | 141，空对象 | 657，打开显示器，回 `ok` 或 `failed` |
| `set_brightness` | `DisplayPanel.vue` 207 | 125，`level` 0–100，可选 `monitorIndex` −1 至 31 | 659，设置亮度并回传显示器列表 |
| `get_brightness` | `DisplayPanel.vue` 138 有事件类型，未找到发出该事件的按钮；页面也读取心跳亮度 | 141，空对象 | 665，回传显示器列表，无显示器回 `no_monitor` |
| `diagnose_power` | `DisplayPanel.vue` 99 | 141，空对象 | 669，回传 `idle_ms`、`requests` 和诊断状态 |
| `set_wake_keep_awake` | 设备页 1336 | 143，整数 `minutes` 0–720 | 346，修改后续唤醒的保持清醒时长，0 为关闭 |
| `set_thermal_guard` | `MetricsPanel.vue` 689 | 175，必需 `enabled`，可选 `cpu_max_c` / `gpu_max_c` / `fan_max_rpm` / `notify_sec` / `action`（`hibernate` 或 `sleep`） | 674，更新高温保护设置 |
| `kill_process` | `MetricsPanel.vue` 718 | 222，必需 `pid` 和 `expected_name`，禁止 PID 0、4 | 749，核对进程名，异步受理回 `accepted`；最终操作结果在本机产生 |
| `set_input_lock` | `InputLockPanel.vue` 188 | 151，`mouse`、`keyboard` 至少一个布尔值；可选整数 `minutes` 1–120 | 376，两者均为假时解除；其余请求按时长启用，回传实际状态和剩余时间 |

以上对照来自代码和迁移文件。旧版实例联调、目标服务的授权验证及真实 Windows 操作分别需要运行证据，网页入队成功仅说明队列已接收请求。

## 构建、配置和下载兼容锚点

- 原 `dormouse/cpp/CMakeLists.txt` 第 24–101 行列出程序源文件，第 228 行定义目标 `dormouse`。导入项包括目标源码及头文件、`src/app.manifest`、`src/app.rc.in`、`src/version.h`、`src/app.ico`、`third_party/nlohmann/json.hpp` 和已注册测试的源码。配置时生成 `app.rc`、`version_history.h`。有 Python 与 Pillow 时可由 `assets/app.png`、`assets/make_ico.py` 重建图标。第 1120–1167 行注册 48 个 CTest 用例。
- `src/config_store.cpp` 第 150 行起优先选择漫游应用数据目录下的 `dormouse`，依次回退到本地应用数据、程序目录。第 259 行起在 `config.toml` 缺失时迁移旧 `settings.json`，保留原文件。`src/device_auth.cpp` 第 55 行起使用相同数据目录管理 `device.json`。
- `src/main.cpp` 第 153 行的单实例标识是 `Local\dormouse.instance.v1`。`src/power.cpp` 第 123–132 行使用无名 Win32 可等待定时器布置唤醒（用户态定时器只能唤醒**睡眠**）；3.38.0 起另由 `src/wake_rtc.cpp` 在任务计划程序注册「唤醒计算机运行此任务」的任务负责从**休眠**唤醒（任务名 `dormouse-wake-<计划 id>`，计划取消或执行后自动注销，启动时清理残留）；远控撤销操作按应用计划 ID 查找。
- `src/updater.cpp` 第 35–67 行按前四个数字段比较版本，缺段补零，忽略 `-` 或 `+` 后缀，相等或解析失败时不提示新版。`src/version.h` 第 147 行给出原相对下载地址的默认站点 `https://vue3.czblog.fun`。
- `src/view/hibernate/index.vue` 第 278、325 行使用服务返回的 C++ 下载地址，缺省时回退到 `/downloads/dormouse.exe`。回滚 C++ 下载时可用上表的 SHA-256 核对旧包。
