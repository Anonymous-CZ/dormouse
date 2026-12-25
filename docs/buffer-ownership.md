# 大缓冲区与图像所有权审计（3.41.x）

第一阶段资源基线的一部分。审计范围：`screenshot/capture.*`、`capture_dxgi.*`、`stitch.h`、
`image_io.*`、`screenshot_overlay.cpp`、`screenshot_scroll.cpp`、`screenshot_host.cpp`、
`pin_window.cpp`、`metrics_host.cpp`、`updater.cpp`、`cloud_link.cpp`、`sound_lock.cpp`。

## 所有权边界

- `screenshot::Snapshot` 拥有 DIB / 内存 DC / `tiles`；抓屏失败与窗口销毁路径都要
  `free_snapshot()`。
- 长截图 `Session` 拥有 `frame_buf`、`thumb` 与 `stitch::State` 画布；会话结束走
  `release_pixel_buffers()`（`stitch::free_all` + swap）。
- 一次输出操作临时拥有最终图像 `img`，复制 / 保存 / 贴图完成后随局部变量析构；贴图窗口
  自己持有副本（`Pin::pixels`）。
- 性能采样的 `Collector` 由当前调度任务用 `shared_ptr` 持有；`stop()` 先停调度器并 join，
  再清快照与云端聚合队列。
- 升级 worker 的投递在 `g_thread_started` 为假时直接丢弃；`stop_worker()` 清队列 / 窗口
  句柄 / 待取结果，避免停后迟到回投。

## 本轮已落地

- `screenshot::dxgi::shutdown()` 释放进程内缓存的 D3D11 设备与上下文，由
  `screenshot_host::shutdown()` 调用。
- `free_snapshot()` 用 swap 释放 `tiles` 与 `backend_error` 容量。
- `snap::Daemon::take()` 改为移动结果；`screenshot_overlay` 的候选链清空改为 swap。
- `metrics_host::stop()` 清 `g_cloud_queue` / `g_cloud_top` / 当前聚合桶。
- `updater` 的 `deliver_check` / `deliver_install` 在锁内检查 `g_thread_started` 再发布；
  `stop_worker()` 清 `g_jobs`、窗口句柄、待取结果并复位消息号。

## 仍可继续优化

- 长截图输出仍会：把画布整拷到 `img` → 剪贴板再建 PNG 与 CF_DIB → 贴图再拷一份
  `Pin::pixels`。4K 时峰值可叠加多份整图；后续可加 rvalue 移动重载 / DIB 直写 /
  `do_save_as` 不跨模态对话框持图。
- `stitch.h` 每拍仍整帧拷贝 `last_frame`，`free_all` 的 `shrink_to_fit` 可改 swap（语义
  等价，收益依赖实现）。
