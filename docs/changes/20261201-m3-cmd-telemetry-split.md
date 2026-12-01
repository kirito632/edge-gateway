# 拆分 main 下行指令路由与双核遥测服务 (M3 3.1/3.2)

- **日期**：2026-12-01
- **类型**：`feature`
- **关联任务**：`specs/v1.2/tasks.md` (`3.1`、`3.2`)
- **涉及模块/文件**：`main/cmd_handler.h`、`main/cmd_handler.c`、`main/telemetry_service.h`、`main/telemetry_service.c`、`main/app_main.c`、`main/CMakeLists.txt`
- **标签**：`#refactor` `#v1.2` `#m3` `#cmd-handler` `#telemetry`

## 1. 问题 / 需求背景
- **目标**：依据 `specs/v1.2/design.md §2.3` 将原先全部耦合在 `main/app_main.c`（871 行）中的下行指令路由与双核遥测/补传任务按职责拆分为独立模块。
- **必要性**：单一文件混杂了控制面 JSON 解析/鉴权/回执、Core 1 周期采集、Core 0 实时/历史双通道发布及系统启动编排，不利于后续维护与独立演进。

## 2. 现状与约束分析
- **约束 1（不变量 #4）**：下行指令消费与回执必须保持 `s_cmd_queue` 异步解耦、`cmd_auth_verify()` 鉴权、`cmd_ack` QoS1 PUBACK 同步回执以及现有 JSON 字段/错误码完全一致。
- **约束 2（不变量 #1）**：`sensor_poll_task` 固定运行于 Core 1（prio 5 / 4096B），`mqtt_live_task`（prio 4 / 3584B）与 `mqtt_upload_task`（prio 4 / 5120B）固定运行于 Core 0；`<= 500ms` 分片喂狗与 `vTaskDelayUntil` 绝对周期逻辑不可退化；`edge_cache_ack()`/`edge_cache_ack_n()` 仅在 Broker PUBACK 后调用。

## 3. 解决方案与设计依据
- **核心改动**：
  1. 新增 `main/cmd_handler.h/.c`：迁移 `s_cmd_queue`、`cmd_handler_on_mqtt_cmd()`、`cmd_handler_publish_ack()`、`handle_single_command()` 与 `cmd_handler_process_pending()`，通过 `cmd_handler_ctx_t` 显式注入运行时访问器（`poll_interval_ms` 读写、复位原因、coredump 分区状态、三任务栈 HWM 与 `ota_done_cb`）。
  2. 新增 `main/telemetry_service.h/.c`：迁移 `s_live_queue`/`s_history_queue`、`sensor_poll_task`、`mqtt_live_task`、`mqtt_upload_task`、`push_ui_snapshot()` 与 `telemetry_service_ui_toggle_sim_offline()`，对外暴露 `telemetry_service_init()`、`telemetry_service_start()`、poll interval 读写、task alive 与栈 HWM 查询接口，并通过 `telemetry_self_test_hook_t` 回调驱动 `check_ota_self_test()`。
  3. 精简 `main/app_main.c` 并在 `main/CMakeLists.txt` 注册新源文件。
- **备选方案与取舍**：未采用全局变量跨文件 `extern`，而是通过 `cmd_handler_ctx_t` 与访问函数显式传递依赖，避免隐式状态耦合。
- **兼容性与不变量核对**：守住不变量 #1、#3、#4；未改变 NVS 键名、Flash 槽位格式或 MQTT Topic/JSON 契约。

## 4. 前后效果与数据对比
| 维度 / 指标 | 改动前 (Before) | 改动后 (After) | 数据来源 / 验证条件 |
|---|---|---|---|
| `main/` 职责划分 | 871 行单文件混杂控制面、采集与编排 | 拆出 `cmd_handler` 与 `telemetry_service`，`app_main.c` 仅余启动与 OTA 自检 | 代码结构审查 |
| 固件体积（默认配置） | `0x16c0f0` bytes（43% free） | `0x16c360` bytes（43% free） | `idf.py build` |
| 宿主机单测 | 23/23 `OK` | 23/23 `OK`（7.168s） | `python -m unittest discover -s tests -v` |

## 5. 验证证据与防回归
- **守护测试**：`tests/test_cmd_auth.py`、`tests/test_dual_channel_payload.py`、`tests/test_ai_workflow_sync.py` 等 23 项既有测试全绿。
- **交付验证**：`python -m unittest discover -s tests -v`（`PASS`）、`idf.py build`（`PASS`，`main/` 零新增警告）。
- **衍生沉淀**：无。
