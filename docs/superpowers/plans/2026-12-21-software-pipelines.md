# 软件联动流水线 Implementation Plan

> 注：3.40.x 已移除「雷神加速成功」触发与「启动游戏」节点，当前语义见设计规格 `docs/superpowers/specs/2026-12-21-software-pipelines-design.md`；本文件是首版实现的历史计划。

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task.

**Goal:** 将固定软件联动改为多流水线、有序节点、手动和自动触发的可执行功能。

**Architecture:** 独立流水线存储模型与纯逻辑校验模块，后台执行器按流水线维护执行上下文，UI 线程只负责触发检测、结果落地和绘制。不同流水线可并行，同一流水线重复触发忽略。

**Tech Stack:** C++17、Win32、自研 CHECK、nlohmann::json、现有 program_control/display/volume/sound_lock/leigod_host。

## Global Constraints

- 只使用 C++17。
- 默认离线构建不变，不新增远控命令。
- 纯逻辑不 include windows.h，并注册独立 CTest。
- 慢调用离开 UI 线程。
- 配置放在 programControl.pipelines，兼容旧固定联动字段。
- 行为改动同步更新 src/version.h。

## Tasks

1. 新增流水线纯逻辑模型、校验、JSON 存储、旧字段迁移和单测。
2. 抽取共享系统设置效果，新增可中断的多流水线后台执行器和结果消息。
3. 接入软件启动/退出边沿、启动时补发开关和雷神成功事件及专用节点。
4. 将软件控制页固定流程卡片替换为多流水线列表和节点编辑器。
5. 更新版本、用户文档、CMake、完整测试和 Release 验收包。
