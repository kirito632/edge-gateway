# Specifications & Milestone Roadmaps (`specs/`)

本目录管理 `esp32-s3-edge-gateway` 各里程碑版本的架构设计演进（`design.md`）与可执行任务清单（`tasks.md`）。

- **Active Spec**: [specs/v1.5/tasks.md](v1.5/tasks.md)
- **Task Planning Convention**: [.agents/skills/plan-tasks/SKILL.md](../.agents/skills/plan-tasks/SKILL.md)（新建、拆分或审计 `specs/<ver>/` 时按需加载）

## 版本台账

| 版本目录 | 状态 | 任务清单 (`tasks.md`) | 设计与排雷 (`design.md`) | 里程碑范围 |
|---|---|---|---|---|
| `v1.5` | `Active` | [v1.5/tasks.md](v1.5/tasks.md) | [v1.5/design.md](v1.5/design.md) | 存储与控制面加固、私有 MQTT 认证、PSRAM/崩溃诊断与文档对齐：修复 v3 坏槽双重扣减与 `seq_id` 模回绕、自包含 `cJSON` 单测与四配置 CI、BLE `NOTIFY_TX` 序号匹配、未对时 `boot_id` 防跨重启重放、`"gw_net"` v2 MQTT 账号密码、PSRAM 无损回退分流、Coredump 崩溃摘要、`ui_ctrl` TWDT/BLE 状态角标与全仓文档同步 |
| `v1.4` | `Completed (Frozen)` | [v1.4/tasks.md](v1.4/tasks.md) | [v1.4/design.md](v1.4/design.md) | NimBLE 安全动态配网、自定义 GATT 服务与共存审计：独立 `"gw_net"` 原子 Blob 与试连上行闸门/切换握手、纯 C11 `ble_prov_core` + `prov_txn` 宿主机单测、LE SC-Only 一次性 LCD Passkey 与 `PHYSICAL`/`REMOTE` 窗口权限、PAGE 长按 3s 恢复入口、BLE 命令白名单与 `Ops Ack`/`Ops Result` 分离、7 场景共存与完整 SRAM/NVS 审计 |
| `v1.3` | `Completed (Frozen)` | [v1.3/tasks.md](v1.3/tasks.md) | [v1.3/design.md](v1.3/design.md) | 并发隔离、锁争用消除与控制面低延迟优化：Flash 缓存/日志拆锁与统计原子化、UI 锁嵌套解除、独立 `cmd_task` 与异步 `cmd_ack`、历史队列防溢丢、迟到 PUBACK 防覆写与 Modbus 离线从站退避 |
| `v1.2` | `Completed (Frozen)` | [v1.2/tasks.md](v1.2/tasks.md) | [v1.2/design.md](v1.2/design.md) | 模块化重构与解耦：`edge_storage` 内部拆分与 OTA 反向依赖解除、`gateway_ui` BSP/视图/状态机分层与网络解耦、`main/` 应用编排瘦身 |
| `v1.1` | `Completed (Frozen)` | [v1.1/tasks.md](v1.1/tasks.md) | [v1.1/design.md](v1.1/design.md) | 可靠性、吞吐与安全加固：宿主机 C 单测与 CI、双核 Modbus 并发与 RS485、Flash 两阶段原子提交与异步 Syslog、缓存 v3 与批量补传、控制面 HMAC/TLS/OTA 自检闭环、LVGL 脏刷新与 Coredump 诊断 |
| `v1.0` | `Completed (Frozen)` | [v1.0/tasks.md](v1.0/tasks.md) | — | 初始基线：双核 FreeRTOS 调度、Modbus RTU、NOR Flash 环形缓存 v2、MQTT QoS1 下行与 NVS、双 OTA 防变砖回滚、LVGL ILI9341 界面 |

## 维护守则

1. **单一活跃入口**：`AGENTS.md` 与 `ai-workflow/` 统一通过本文件的 `Active Spec` 定位当前进度主记录（由 `tests/test_ai_workflow_sync.py` 自动守护）。
2. **职责分离**：方案背景、根因排查与备选取舍写进 `<ver>/design.md`；`<ver>/tasks.md` 仅保留纯目标态原子任务（手写文件 ≤5 个、标明 `Track / Redlines / Verify / Depends on`、分离 `Offline Gate` 与 `Hardware/Sim Gate`）。
