# 后台线程生命周期清单

本清单是第一阶段资源基线的一部分。线程必须有明确启动条件、停止信号和 join；结果不能在宿主生命周期结束后回投。

| 模块 | 线程 / worker | 启动条件 | 停止入口 | 本阶段状态 |
|---|---|---|---|---|
| 主调度 | `main.cpp` scheduler | 正常 GUI / 调度模式 | `stop_scheduler` | `std::jthread` + `stop_token` |
| 热键 | `hotkey_host` hook thread | 热键功能启用 | `hotkey_host::stop` | `std::jthread` + `stop_token`（钩子线程仍走 Win32 消息循环） |
| 输入锁 | `input_lock` hook thread | 输入锁启用 | `input_lock::stop` | `std::jthread` + `stop_token`（钩子线程仍走 Win32 消息循环） |
| 显示 | `display_host` worker | 显示后台请求 | `display_host::stop` | `std::jthread` + `stop_token` |
| 软件联动 | `process_probe::Worker` | 存在进程触发流水线 | `stop_process_probe` | `runtime_scheduler::Scheduler`（单 worker，按需启停） |
| 流水线执行 | `pipeline_host` worker | 手动或边沿触发 | `pipeline_host::stop` | `std::jthread` + `stop_token`，每条流水线独立 |
| 程序启停 | `program_runner` worker | 页面发起启停 | `program_runner::stop` | `std::jthread` + `stop_token`，经 `stop_callback` 桥接中断标志 |
| 性能采样 | `metrics_host` sampler | 性能监控开启 | `metrics_host::stop` | `runtime_scheduler::Scheduler`（单 worker，按需启停） |
| 结束进程 | `metrics_host` kill worker | 发起结束进程 | `request_kill` / `metrics_host::stop` | `std::jthread`，退出前 join |
| 升级 | `updater` worker | 配对版启动或手动检查 | `updater::stop_worker` | `std::jthread` + `stop_token`，下载块间检查取消 |
| 截图 UIA | `snap::Daemon` | 元素识别请求 | `Daemon::stop` | `std::jthread` + `stop_token` |
| 托盘 | `tray` thread | 托盘初始化 | `tray::stop` | `std::jthread` + `stop_token`，保留线程亲和性 |
| 声音锁 | `sound_lock` worker | 声音锁开启 | `sound_lock::stop` | `std::jthread` + `stop_token` |
| 任务栏提示 | `taskbar_tip` worker | 功能开启 | `taskbar_tip::stop` | `std::jthread` + `stop_token` |
| 云控 | `window.cpp` 的 `cloud_thread` | 主窗口启动 | `cloud_thread.request_stop()` + join | `std::jthread` + `stop_token` |
| 日志 | `debug_log::AsyncWriter` | 热键钩子启用 | `stop` | `jthread`，停止时排空队列 |

## 统一 worker 调度器

`src/runtime_scheduler.h` 提供第一阶段的统一 worker 调度器 `runtime_scheduler::Scheduler`：
单个 worker 线程，`submit` 立即任务、`post_after` / `post_at` 截止时间任务、`cancel` 未开始
任务、`stop` 拒收新任务并 join、`wait_idle` 等待排空。等待走 condition_variable 的
`wait_until` 到最近 deadline（事件唤醒，不轮询空转）；任务只通过窗口消息或线程安全队列
回投 UI，禁止直接操作 UiState。首批试点：`process_probe::Worker` 与 `metrics_host` 采样
已改走调度器，其余按计划分批接入。

`display_host` 的 worker 是「两个覆盖式请求槽 + 1s 空闲设备观察拍 + 序号新鲜度」的状态机，
不是任务队列：逐请求 `submit` 会退化成排队并破坏序号契约，硬套需另造 pump 状态机。
本轮评估后暂保留现有 `std::jthread` + 条件变量，风险大于收益。

## 生命周期契约

- `start()` 可重复调用，不能重复创建线程。
- `stop()` 可重复调用，必须阻塞到线程退出。
- 先禁止生产者，再请求停止、唤醒、join，最后释放结果和句柄。
- 统一 worker 使用 `std::jthread` 持有线程、`std::stop_token` 传递停止信号；停止后不得再发布结果或回投窗口消息。
- worker 不直接持有 UI 对象，只通过消息或结果队列回投。
- 新增线程必须同步更新本清单，并增加停止和重复启动测试。
