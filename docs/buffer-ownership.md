# 大缓冲区与图像所有权审计（3.41.x）

第一阶段资源基线的一部分。审计范围：`screenshot/capture.*`、`capture_dxgi.*`、`stitch.h`、
`image_io.*`、`screenshot_overlay.cpp`、`screenshot_scroll.cpp`、`screenshot_host.cpp`、
`pin_window.cpp`、`metrics_host.cpp`、`updater.cpp`、`cloud_link.cpp`、`sound_lock.cpp`。

## 所有权边界

- `screenshot::Snapshot` 拥有 DIB / 内存 DC / `tiles`；抓屏失败与窗口销毁路径都要
  `free_snapshot()`。
- 长截图 `Session` 拥有 `frame_buf`、`thumb` 与 `stitch::State` 画布；会话结束走
  `release_pixel_buffers()`（`stitch::free_all` + swap）。
- 一次输出操作临时拥有最终图像 `img`，复制 / 保存完成后随局部变量析构；贴图窗口接管
  这块像素缓冲（`Pin::pixels8` / `pixels32`，由 `show_pin_owned` 移入），不再复制一份。
- 性能采样的 `Collector` 由当前调度任务用 `shared_ptr` 持有；`stop()` 先停调度器并 join，
  再清快照与云端聚合队列。
- 升级 worker 的投递在 `g_thread_started` 为假时直接丢弃；`stop_worker()` 清队列 / 窗口
  句柄 / 待取结果，避免停后迟到回投。

## 3.41.10–3.41.11 已落地

- 长截图抓帧改走 `stitch_frame_owned()`：与 `State::last_frame` 交换缓冲，省掉每拍一次
  整帧 `memcpy`；`RowCanvas` 新块不再先清零，`build_final_image()` 用 reserve + 分块追加
  避免整图清零，标注画布输出改用 `assign` 直接拷贝。
- 长截图抓帧复用常驻 DIB section 与内存 DC（尺寸固定到会话结束），不再每拍创建 / 销毁
  最多 32MiB 的位图与 DC；会话结束由 `release_pixel_buffers()` 归还。
- 贴图 `show_pin_owned()` 接管调用方的 `uint8` / `uint32` 像素缓冲（长截图、覆盖层、
  剪贴板三路），不再在 `Pin` 内复制整图；`Pin::bytes()` 统一两种存储。
- 长截图「另存为」先弹对话框，选定路径后才合成最终图；模态等待期间不再持有整图。
  标注在弹框前取快照，`g.busy` 期间低级鼠标钩子放行（不吞对话框点击、也不产生新标注），
  避免对话框期间的状态变化混进保存图。
- 剪贴板复制改为直接写 HGLOBAL：CF_DIB 头与倒序像素直接落块，PNG 编码流的全局块直接
  转交剪贴板（`GlobalBlock` RAII 管失败路径），去掉 DIB/PNG 的 vector 中转与整图副本。
- 新增 `screenshot/dib_math.h` 与 `test_dib_math`，钉死 CF_DIB 自底向上行序、pitch 与
  总字节计算；`test_stitch` 补 owned 缓冲交换与输出追加的一致性断言。

### 上一轮（3.41.9）

- `screenshot::dxgi::shutdown()` 释放进程内缓存的 D3D11 设备与上下文，由
  `screenshot_host::shutdown()` 调用。
- `free_snapshot()` 用 swap 释放 `tiles` 与 `backend_error` 容量。
- `snap::Daemon::take()` 改为移动结果；`screenshot_overlay` 的候选链清空改为 swap。
- `metrics_host::stop()` 清 `g_cloud_queue` / `g_cloud_top` / 当前聚合桶。
- `updater` 的 `deliver_check` / `deliver_install` 在锁内检查 `g_thread_started` 再发布；
  `stop_worker()` 清 `g_jobs`、窗口句柄、待取结果并复位消息号。

## 仍可继续优化

- `grab_frame()` 仍每拍把常驻 DIB 的像素 `memcpy` 到 `frame_buf`（owned 交换要求
  `vector` 缓冲）；要省掉这一次拷贝需要让 `last_frame` 改为可指向 DIB bits 的视图。
- `stitch::start()` 仍为 `last_frame` 预分配并清零 `w*h`（4K 约 32MB）；首次抓帧前
  其实可以延迟分配，但 owned 交换要求调用方与状态各有一块同尺寸缓冲。
- 普通截图 `region_to_bgra()` 仍先分配零初始化临时缓冲再交给 GDI+ 绘制；4K 单次输出
  可再省一次清零，但当前路径只持有一份临时图，已不是主要峰值来源。
- `Pin` 的 GDI+ `Bitmap` 仍由 GDI+ 内部持有绘制缓存（不归我们控制）；贴图窗口的
  `mem_bmp` 只在尺寸增长时重建，已复用。
