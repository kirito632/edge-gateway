# Specifications & Milestone Roadmaps (`specs/`)

本目录管理 `esp32-s3-edge-gateway` 各里程碑版本的架构设计演进（`design.md`）与可执行任务清单（`tasks.md`）。

- **Active Spec**: [specs/v1.3/tasks.md](v1.3/tasks.md)
- **Task Planning Convention**: [.agents/skills/plan-tasks/SKILL.md](../.agents/skills/plan-tasks/SKILL.md)（新建、拆分或审计 `specs/<ver>/` 时按需加载）

## 版本台账

| 版本目录 | 状态 | 任务清单 (`tasks.md`) | 设计与排雷 (`design.md`) | 里程碑范围 |
|---|---|---|---|---|
| `v1.3` | `Active` | [v1.3/tasks.md](v1.3/tasks.md) | [v1.3/design.md](v1.3/design.md) | 并发隔离、锁争用消除与控制面低延迟优化：Flash 缓存/日志拆锁与统计原子化、UI 锁嵌套解除、独立 `cmd_task` 与异步 `cmd_ack`、历史队列防溢丢、迟到 PUBACK 防覆写与 Modbus 离线从站退避 |
| `v1.2` | `Completed (Frozen)` | [v1.2/tasks.md](v1.2/tasks.md) | [v1.2/design.md](v1.2/design.md) | 模块化重构与解耦：`edge_storage` 内部拆分与 OTA 反向依赖解除、`gateway_ui` BSP/视图/状态机分层与网络解耦、`main/` 应用编排瘦身 |
| `v1.1` | `Completed (Frozen)` | [v1.1/tasks.md](v1.1/tasks.md) | [v1.1/design.md](v1.1/design.md) | 可靠性、吞吐与安全加固：宿主机 C 单测与 CI、双核 Modbus 并发与 RS485、Flash 两阶段原子提交与异步 Syslog、缓存 v3 与批量补传、控制面 HMAC/TLS/OTA 自检闭环、LVGL 脏刷新与 Coredump 诊断 |
| `v1.0` | `Completed (Frozen)` | [v1.0/tasks.md](v1.0/tasks.md) | — | 初始基线：双核 FreeRTOS 调度、Modbus RTU、NOR Flash 环形缓存 v2、MQTT QoS1 下行与 NVS、双 OTA 防变砖回滚、LVGL ILI9341 界面 |

## 维护守则

1. **单一活跃入口**：`AGENTS.md` 与 `ai-workflow/` 统一通过本文件的 `Active Spec` 定位当前进度主记录（由 `tests/test_ai_workflow_sync.py` 自动守护）。
2. **职责分离**：方案背景、根因排查与备选取舍写进 `<ver>/design.md`；`<ver>/tasks.md` 仅保留纯目标态原子任务（手写文件 ≤5 个、标明 `Track / Redlines / Verify / Depends on`、分离 `Offline Gate` 与 `Hardware/Sim Gate`）。
