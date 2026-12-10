# 抽离 OTA 自检模块并完成 M3 / v1.2 架构重构收口 (3.3/3.4)

- **日期**：2026-12-01
- **类型**：`feature`
- **关联任务**：`specs/v1.2/tasks.md` (`3.3`、`3.4`)
- **涉及模块/文件**：`main/ota_self_test.h`、`main/ota_self_test.c`、`main/app_main.c`、`main/CMakeLists.txt`
- **标签**：`#refactor` `#v1.2` `#m3` `#ota-self-test` `#closeout`

## 1. 问题 / 需求背景
- **目标**：完成 `specs/v1.2/tasks.md` M3 最后一步——将 OTA 业务自检与完成回调从 `main/app_main.c` 抽离，使 `app_main.c` 收敛为纯系统启动编排入口，并执行 `v1.2` 全量回归与依赖复核收口。
- **必要性**：继 `cmd_handler`（3.1）与 `telemetry_service`（3.2）拆出后，`app_main.c` 仍保留了 `check_ota_self_test()` 与 `on_ota_done()` 业务自检逻辑；将其独立为 `ota_self_test` 可完成 `main/` 领域边界闭环。

## 2. 现状与约束分析
- **约束 1（不变量 #5）**：`PENDING_VERIFY` 固件必须等待 Core 1 采集任务、Core 0 实时/历史任务及 Wi-Fi/MQTT/Broker ACK 全部就绪后才调用 `edge_ota_confirm_valid()`，并在确认有效后同步通知 `edge_storage_set_ota_pending_verify(false)` 解除写保护；超时则触发 `edge_ota_rollback_and_reboot("self-test timeout")`。
- **约束 2（不变量 #6）**：不能引入组件循环依赖，且默认与生产安全配置（`sdkconfig.defaults.prod`）均须零新增警告通过。

## 3. 解决方案与设计依据
- **核心改动**：
  1. 新增 `main/ota_self_test.h/.c`：迁移 `ota_self_test_init()`、`ota_self_test_tick()` 与 `ota_self_test_on_ota_done()`，通过 `ota_self_test_ctx_t` 注入 `boot_time_us`、三任务存活检查回调及 `publish_ack` 回调。
  2. 收敛 `main/app_main.c` 至 **178 行**（原 871 行）：仅保留复位原因记录、`coredump` 分区探测、组件初始化顺序控制、上下文注入与 `telemetry_service_start()` 拉起入口，并在 `main/CMakeLists.txt` 注册 `ota_self_test.c`。
  3. 执行 M3 / v1.2 依赖与规模复核：组件依赖严格单向无环（`edge_storage`/`modbus_rtu` → `edge_ota`/`net_mqtt` → `gateway_ui` → `main`）。
- **备选方案与取舍**：通过轻量回调上下文解耦 `ota_self_test` 与 `telemetry_service`/`cmd_handler`，避免 `main/` 内部模块互相 `#include`。
- **兼容性与不变量核对**：守住不变量 #1–#6；NVS 键、Flash 布局与 MQTT 契约无变更。

## 4. 前后效果与数据对比
| 维度 / 指标 | 改动前 (Before, v1.1 末) | 改动后 (After, v1.2 末) | 数据来源 / 验证条件 |
|---|---|---|---|
| `main/app_main.c` 行数 | 871 行（单文件混杂全应用逻辑） | **178 行**（纯启动编排入口） | 文件行数统计 |
| 默认 / 生产配置固件体积 | `0x16c0f0`（M2 末） | `0x16c430` bytes（43% free，双配置） | `idf.py build` + `sdkconfig.defaults.prod` |
| Wokwi CLI 20s 实测 | 未在 v1.2 验证 | `boot_id=1`, `seq=1..16`, 断网缓存回填 + 10s 息屏通过 | `wokwi-cli --timeout 20000 .` |

## 5. 验证证据与防回归
- **守护测试**：`tests/` 全量 23 项单测（含 `test_ai_workflow_sync.py`、`test_c_host_suite.py`、`test_cmd_auth.py`、`test_dual_channel_payload.py`）。
- **交付验证**：
  - `python -m unittest discover -s tests -v`：`PASS`（23/23 `OK`，6.302s）
  - 默认与 `sdkconfig.defaults.prod` `idf.py build`：`PASS`（均 `0x16c430` bytes，`main/` 零编译警告）
  - `wokwi-cli --timeout 20000 .`：`PASS`（启动、Core 0/1 任务、断网 Flash FIFO 补传、QoS0/QoS1 PUBACK、SNTP 校时、10s 息屏，零 TWDT/panic）
  - MQTTX 外部远程指令与物理按键交互：`MANUAL`
- **衍生沉淀**：在 `ai-workflow/MEMORY.md` 补充 `wokwi-cli` 用户目录与非沙箱运行提示。
