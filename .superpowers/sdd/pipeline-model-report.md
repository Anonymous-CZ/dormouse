# 软件联动流水线模型报告

## 已完成

- `automation_pipeline_math.h` 提供触发器、节点、流水线模型和纯逻辑校验。
- `automation_pipeline_store.h/.cpp` 提供 JSON 往返、`programControl.pipelines` 读写和旧固定联动字段迁移。
- 新增 `test_automation_pipeline_store`，覆盖校验、持久化和迁移。

## 验证

- 先注册测试并配置时确认源文件不存在，CMake 以缺少 `src/automation_pipeline_store.cpp` 失败。
- 随后构建 `test_automation_pipeline_store` 成功。
- `ctest --test-dir build -C Release -R test_automation_pipeline_store --output-on-failure` 通过。

## 疑虑

迁移阶段暂以旧字段生成等价节点，雷神专用节点和失效软件引用的执行期处理留给后续执行器与 UI 任务。当前模型保留 `migration_error` 供后续界面展示。
