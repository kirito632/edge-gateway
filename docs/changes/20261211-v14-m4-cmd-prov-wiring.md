# 实现控制面认证解耦、BLE 命令白名单、Core 0 配网 Worker 与全链路编排 (v1.4 M4 4.1/4.2)

- **日期**：2026-12-11
- **类型**：`feature`
- **关联任务**：`.ai-tasks/20261210-v14-m4-cmd-prov-wiring/task.md`（`specs/v1.4/tasks.md` `4.1`, `4.2`）
- **涉及模块/文件**：`main/cmd_handler.{h,c}`、`main/prov_worker.{h,c}`、`main/app_main.c`、`main/CMakeLists.txt`、`tests/test_cmd_auth.py`、`ai-workflow/STATES.md`
- **标签**：`#cmd-handler` `#ble-ops` `#prov-worker` `#security` `#coexistence`

## 1. 问题 / 需求背景
- **现象或目标**：在 M1~M3 完成 `gw_net` 原子存储、`net_mqtt` 切换握手与上行闸门、`ble_prov_core`/`prov_txn` 纯 C 核心、`ble_gateway` 安全传输及 `gateway_ui` 长按 3s / Passkey 覆盖层之后，需要将 MQTT 与 BLE 双入口统一汇入控制面并严格隔离鉴权与命令权限，同时落地 Core 0 配网编排任务并在 `app_main` 完成全链路接线。
- **为何判定为问题 / 必要性**：BLE 入口绕过 MQTT HMAC，若不通过入口层强制标注 `source` 并执行命令白名单，存在高危指令越权或 JSON 伪造 `source` 风险；此外 `get_status` 需暴露内部 SRAM/DMA/PSRAM 与 BLE/配网诊断指标以支撑 4.4 共存审计（关联 `AGENTS.md` 不变量 #1、#3、#4、#6）。

## 2. 现状与约束分析
- **线程安全与锁边界**：`cmd_task` 与 `prov_worker` 均运行于 Core 0，严禁直调 NimBLE API，所有 BLE 回执与状态通知必须经由 `ble_gateway` 有界异步队列由 `ble_tx` 发送；Core 1 `gateway_ui` 长按 3s 回调仅非阻塞投递事件至 Core 0 `prov_worker`。
- **OTA 互斥与资源约束**：通过 `edge_ota_get_state() != EDGE_OTA_STATE_IDLE` 与 `edge_ota_is_pending_verify()` 实现配网与 OTA 双向互斥；当 `CONFIG_GATEWAY_BLE_ENABLE=n`（默认 Wokwi 配置）时，`prov_worker_start()` 跳过创建后台任务，保持零额外栈开销。

## 3. 解决方案与设计依据
- **核心改动思路**：
  1. `main/cmd_handler.{h,c}` 将队列元素扩展为 `cmd_message_t`（`source` 仅由 `cmd_handler_on_mqtt_cmd()` / `cmd_handler_on_ble_cmd()` 写入、严禁从 JSON 解析，`payload[513]`，队满返 `ESP_ERR_NO_MEM`）；MQTT 走 `cmd_auth_verify()`，BLE 走 §2.2.3 白名单（拒 `ota`/`rollback`/`factory_reset`/`ble_adv(true)` 返 `ble_cmd_forbidden`，`net_reset`/`ble_unpair_all` 非 `PHYSICAL` 窗返 `PHYSICAL_WINDOW_REQUIRED`）；配网非 `IDLE` 时 MQTT `ota`/`rollback` 返 `prov_in_progress`；BLE 长回执（如 `get_status`）拆分为 `Ops Ack(more:true)` + `Ops Result` Long Read（`<= 1KB`，不含 `wifi_pass`），BLE `reboot` 等待 `wait_ble_notify_tx()` 或超时；`get_status` 向后兼容新增内部内存/DMA/PSRAM/BLE/配网与任务栈水位字段。
  2. 新增 `main/prov_worker.{h,c}` 运行于 Core 0（5120B 栈、prio 4、200ms 分片喂 TWDT 20s），独占驱动 `prov_txn` 执行关上行闸门 → `net_mqtt_reconfigure()` → 监测 `tx_id` 匹配 `GOT_IP && MQTT && SUBACK` → 原子写 `"gw_net"` → 开闸门 Notify `APPLIED`，失败自动 `ROLLBACK -> RECOVERING` 恢复旧网并开闸门 Notify `FAILED(err, recovered)`；支持 `PHYSICAL` 窗 `force_save`、`net_reset` 与 UI 长按 3s 物理窗请求。
  3. `main/app_main.c` 与 `main/CMakeLists.txt` 完成全链路接线：首次启动无持久化 `"gw_net"` 且 BLE 启用时自动打开 `PHYSICAL` 窗，转发 Passkey 回调至 `gateway_ui`。
- **备选方案与取舍（Why Not）**：未在 `cmd_handler` 中维护两套业务执行路径，而是入口层解耦认证与白名单后汇入同一 `handle_single_command()`，避免业务分叉；`prov_worker` 仅在 `ble_gateway_is_enabled()` 时启动任务，兼顾 Wokwi 零开销与真机完整配网能力。
- **兼容性与不变量核对**：守住不变量 #1/#3/#4/#6；既有 MQTT `cmd_ack` 与 `get_status` 字段全量向后兼容；`ai-workflow/STATES.md` 已同步更新 `app_main` 并登记 `prov_worker`。

## 4. 前后效果与数据对比
| 维度 / 指标 | 改动前 (Before) | 改动后 (After) | 数据来源 / 验证条件 |
|---|---|---|---|
| 宿主机全量单测 | 32/32 PASS | 37/37 PASS（新增 `TestBleCmdPolicy` 5 用例） | `python -m unittest discover -s tests -v` |
| `default` 固件体积 (`CONFIG_GATEWAY_BLE_ENABLE=n`) | `0x176cc0` 字节（41% 空闲） | `0x179f30` 字节（41% 空闲，零新增警告） | `idf.py build`（exit 0） |
| `default + ble` 完整链接 NimBLE 体积与 DIRAM | 未链接 NimBLE 主体（`0x1787b0`B） | `0x1b1af0` 字节（**32% / 845KB 空闲**），DIRAM `230,739B` (67.51%，余 `111,021B`) | `SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.ble" idf.py -B build_ble -D SDKCONFIG=build_ble/sdkconfig build size` |

## 5. 验证证据与防回归
- **守护测试**：`tests/test_cmd_auth.py::TestBleCmdPolicy`（新增 5 个白名单、防伪造与 OTA 互斥用例）、`tests/test_ai_workflow_sync.py`、`tests/test_c_host_suite.py`
- **交付验证**：宿主机单测 `PASS:UNIT`（37/37）；`default` 与 `default + ble` 双配置 `idf.py build` `PASS:BUILD`（首次完整链接 NimBLE，零新增警告）；真机配网与 BLE 运维交互归口 4.4 Checkpoint。
- **衍生沉淀**：无。
