# 阶段 0：最小性能基线

本阶段只补齐**能复盘、能对比**的最小指标，不追求完整 profiler：

- 主窗口每秒重绘次数（`frame_count`）
- 单帧绘制耗时（`frame_avg_us` / `frame_max_us`，从 `BeginPaint` 到 `EndPaint`，含双缓冲与 `BitBlt`）
- 文本测量耗时（`text_measure_count` / `text_measure_avg_us`，覆盖 `measure_text` 与 `draw_text` 的 `MeasureString`）
- 页面切换延迟（`page_switch_avg_us` / `page_switch_max_us`，从 `UiState::set_page()` 到首帧绘制完成）

## 开启方式

```powershell
# 默认写入 %APPDATA%\dormouse\profile.csv
.\dormouse.exe --profile

# 也可用环境变量，适合脚本 / 自动化
$env:DORMOUSE_PROFILE = "1"
.\dormouse.exe

# 或指定输出路径（沙盒、临时目录、对比基线）
$env:DORMOUSE_PROFILE = "1"
$env:DORMOUSE_PROFILE_PATH = "D:\baseline\profile-scenario-home.csv"
.\dormouse.exe
```

关闭：不传 `--profile`、不设 `DORMOUSE_PROFILE`，或把它设为 `0`。关闭时所有采样入口只多一次分支（稳态一次原子读），不取 QPC、不分配、不写盘；`WM_TIMER` 心跳里的 `profiler::tick()` 也只是立即返回。

`--profile` 是内部诊断开关，不进入普通用户流程；窗口标题、页面行为与文案不变。

## CSV 字段

```text
elapsed_s,page,frame_count,frame_avg_us,frame_max_us,text_measure_count,
text_measure_avg_us,page_switch_count,page_switch_avg_us,page_switch_max_us
```

- `page`：该秒结束时最后绘制的页面枚举值（`Home=0`、`Plans=1`、`Wake=2`、`Programs=3`、`Settings=4`、`Display=5`、`Metrics=6`、`Screenshot=7`）。
- `frame_count`：该秒主窗口实际 `WM_PAINT` 完成帧数，不是 `InvalidateRect` 请求数。
- `frame_avg_us / frame_max_us`：单帧完整绘制耗时（从 `BeginPaint` 到 `EndPaint`，含双缓冲与 `BitBlt`），单位微秒。
- `text_measure_count / text_measure_avg_us`：该秒文本测量次数与平均单次耗时。
- `page_switch_count / page_switch_avg_us / page_switch_max_us`：该秒内页面切换次数与「导航请求 → 首帧完成」延迟。启动后的第一帧不算切换（初始页按 `Home` 计）。窗口隐藏期间导航会把隐藏等待也算进延迟，长间隔只适合看 `page_switch_count`；恢复可见后看单次 `page_switch_avg_us`。

## 采集场景

按计划阶段 0 的 8 个场景各采一份文件，每份运行 30~60 秒；同一场景至少重复 3 次，取中位数并把最大值留在文件里备查：

1. 托盘隐藏待机。
2. 首页前台待机。
3. 显示与音量页。
4. 性能监控开启。
5. 软件联动配置 10 个目标。
6. 长截图 1080p 和 4K 选区。
7. 窄窗口和 200% DPI。
8. 多显示器不同 DPI。

同时用 `tools/resource_baseline.cpp`（`resource_baseline.exe`）采同一场景的 CPU、私有工作集、提交内存、线程、句柄、GDI/USER 对象与磁盘写入；Argus 看常驻趋势，ETW/WPR 只在需要定位具体调用热点时再开。

## 本轮不包含的指标

以下仍留给后续阶段，不阻塞 [渲染后端抽象](rendering-backend.md) 的验证：

- 每个后台线程的唤醒次数（需要给各 worker 统一打点）。
- 文本布局 / 字体回退 / 命中测试的独立耗时。
- 页面内部局部重绘区域统计。
- 长截图画布容量、峰值提交内存、输出阶段峰值的专用字段（当前先用 `resource_baseline` 的进程级内存与 GDI 对象趋势观察）。
