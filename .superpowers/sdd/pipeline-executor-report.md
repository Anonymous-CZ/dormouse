# 流水线后台执行器与系统设置效果

## 范围

- `automation_pipeline_math.h` 增加节点顺序执行、禁用节点跳过、失败/中断结束以及稳定 ID 在途集合的纯逻辑。
- `gui/pipeline_host` 接收流水线和软件配置值快照，按流水线独立线程执行。重复运行忽略、不同 ID 并行，延迟通过 condition_variable 中断，软件关闭复用 program_control 的 abort。进度、节点结果及最终结果经 FIFO 队列与 HWND/PostMessage 回投。软件启停结果携带 program_runner::Result，UI 层负责记账。
- `gui/automation_effects` 串行处理系统设置节点与旧联动批处理。第一次修改前采集主音量/静音、各屏亮度、声音锁开关/限制强度，显式恢复后清空。屏幕恢复按设备名定位，目标不存在时失败。硬件不可用时返回原因，失败不自动回滚。
- 旧 display_host 的 ApplyAutomation 批处理调用共享效果层，原请求与回读结构保留。雷神节点提供可注入回调，无适配器明确返回失败。本阶段仅实现执行器及效果，后续阶段负责接入 UI、实际雷神适配和版本。

## 验证

- 先新增 `test_pipeline_execution`，首次构建因缺 API 失败；提供空实现后，Debug CTest 出现 10 条预期失败断言（RED）；填入执行状态实现后 1/1 通过（GREEN）。
- `test_pipeline_host` 在执行器源文件创建前配置失败。加入源文件后，Debug CTest 2/2 通过（包括纯逻辑测试）。后台测试覆盖不同流水线并行、重复运行拒绝、HWND 结果消息、无快照恢复、雷神适配缺失和长延迟退出中断。
- Debug 全量构建成功，CTest 64/64 通过。Release 相关目标构建成功，CTest 5/5 通过（纯执行、后台、存储、软件启停、旧联动逻辑）。

## 接入注意事项

- `pipeline_host::trigger` 返回 `Accept`、错误消息和单调 `run_id`。UI 应按 `run_id` 更新运行态，按 `Result.kind` 区分节点开始、节点完成和流水线完成，处理 `Result.program` 时沿用现有记账路径。`system_changed` 为真时刷新显示系统状态并按现有声音锁持久化路径落地。窗口退出先 stop 流水线，再停声音锁及 display_host。
- 雷神适配函数由调用方注入，捕获上下文必须具备线程安全性并响应 abort。提权启动可能等待 UAC，现有 Windows API 无法中断该调用。
- 真实音频设备、显示器 DDC/WMI 及声音锁写入暂未上机实测。快照按当前默认音频端点读取，设备切换和显示设备名重新分配时可能无法恢复原硬件；保存的亮度以现有百分比语义还原。不同流水线设置串行化，外部系统操作可在期间改变硬件状态。
