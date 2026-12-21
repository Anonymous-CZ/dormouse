# 软件联动流水线模型修复报告

## 范围

只修 `automation_pipeline_math.h` 与 `automation_pipeline_store.cpp` 的模型/存储缺陷，补充
`test/test_automation_pipeline_store.cpp`。不实现 UI、执行器和版本号。

## 修复内容

### automation_pipeline_math.h

- `validate(const Pipeline&)`：
  - 校验重复 node id；
  - 拒绝未知 `NodeKind` / `TriggerKind`，不再让未知类型混进模型；
  - 节点专属参数：Delay / WaitGameExit 超时 0~3600000，SetVolume / SetBrightness /
    SoundLockLimit 0~100，SoundLock 只接受 0 或 1，StartProgram / StopProgram / StartGame
    必须有 program_id，无参节点不接受 value 或 program_id。
- 新增 `validate(const Pipeline&, const std::vector<std::string>& enabled_program_ids)`：
  检查触发器与 program 类节点的 program_id 是否引用已启用软件。
- 新增进程边沿纯逻辑：`ProcessEdge`、`process_edge`、
  `process_edge_matches_trigger`、`should_trigger_process`（含首次采样
  `fire_if_already_running`），同一运行状态不重复触发。
- 新增 `can_trigger_when_running(bool)`：同一流水线执行中再次触发被忽略。
- 新增快照判定：`SnapshotState`、`should_capture_snapshot`、`mark_snapshot_captured`、
  `should_restore_snapshot`、`clear_snapshot`、`restore_snapshot`；只在首次改变设置前
  采集快照，恢复后清空，无快照恢复也安全成功。

### automation_pipeline_store.cpp

- `from_json` 的字符串/布尔/整数读取全部改为先做类型检查的兜底读取，字段缺失或类型错误
  不再让 nlohmann 抛异常；非对象/数组输入安全返回空 Store。
- 未知 node type 解析为 `NodeKind::Unknown`（不再是 `Delay`）；序列化写回 `"unknown"`，
  可被 `validate` 拒绝。
- `write_settings` 遇到非对象 settings 或非对象 `programControl` 时重建对象，不抛异常。
- 旧 `programControl.profiles` 固定联动字段迁移到可执行/停用流水线：
  - 保留流程名、启用状态、process_start/leigod_success 触发；
  - 继承旧 tick 首次看到进程即进入的语义（`fire_if_already_running = true`）；
  - 迁移音量、亮度、声音锁（优先 `automationApplySoundLock`，缺省回退旧
    `automationSoundLock`）、启动目标、雷神停止；
  - 迁移恢复等待语义：`automationGraceSec` 转为毫秒 Delay 并生成 WaitGameExit /
    RestoreSnapshot 节点；
  - 无法无损迁移（如未知触发器、非法引用）的配置生成 `enabled=false` 且带
    `migration_error` 的停用流水线，避免升级后静默执行旧规则。

## TDD 与测试

先扩展测试并构建，确认新测试因缺少 API 编译失败（RED），再实现到全部通过（GREEN）。

执行：

```powershell
cmake --build build --config Release --target test_automation_pipeline_store --parallel
ctest --test-dir build -C Release -R test_automation_pipeline_store --output-on-failure
cmake --build build --config Release --target test_program_automation_math test_leigod_automation_math --parallel
ctest --test-dir build -C Release -R "test_automation_pipeline_store|test_program_automation_math|test_leigod_automation_math" --output-on-failure
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure --no-tests=error
```

结果：相关 3 个测试 3/3 通过；全量 Release ctest 62/62 通过。

## 文件

- `src/automation_pipeline_math.h`
- `src/automation_pipeline_store.cpp`
- `test/test_automation_pipeline_store.cpp`
