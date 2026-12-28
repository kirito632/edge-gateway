# 接入 Core 0 BLE 状态快照推送并核对 OTA 自检非阻塞边界 (v1.4 M4 4.3)

- **日期**：2026-12-11
- **类型**：`feature`
- **关联任务**：`.ai-tasks/20261211-v14-m4-telemetry-ble-status/task.md`（`specs/v1.4/tasks.md` `4.3`）
- **涉及模块/文件**：`main/telemetry_service.{h,c}`、`main/app_main.c`、`ai-workflow/STATES.md`
- **标签**：`#telemetry` `#ble-notify` `#dual-core` `#ota-self-test`

## 1. 问题 / 需求背景
- **现象或目标**：在 `ble_gateway` 与控制面接线完成后，需要由 Core 0 遥测路径周期性向 `Device Status` 特征值推送最新采集、网络、缓存、OTA 与内部空闲 SRAM 快照，并在关键状态跃迁时高优先级穿透限流通知，同时核对 `ota_self_test` 与试连期上行闸门的防阻塞/防误删边界。
- **为何判定为问题 / 必要性**：若在 Core 1 `sensor_poll_task` 中推送 BLE 状态会引入锁竞争并影响工业采样实时性；若 `ota_self_test` 依赖 BLE 状态或试连期放行缓存回放，会违背 `AGENTS.md` 不变量 #1、#4、#5。

## 2. 现状与约束分析
- **非阻塞与隔离核对**：
  - `main/ota_self_test.c::ota_self_test_tick()` 仅检查 4 个核心任务心跳与 Wi-Fi/MQTT/Broker ACK，完全不受 BLE 状态阻塞。
  - `main/telemetry_service.c` 中 `mqtt_live_task` 与 `mqtt_upload_task` 的所有发布与缓存回放均以 `net_mqtt_is_connected()` 门控，试连期关闭上行闸门后绝不误放行离线缓存或执行 `edge_cache_ack()`。
- **解耦约束**：`telemetry_service` 仅依赖 `ble_prov_core.h` 的纯 C 快照结构，通过回调函数注入 `ble_gateway_update_status()`，保持低耦合。

## 3. 解决方案与设计依据
- **核心改动思路**：
  1. `main/telemetry_service.h` 新增 `telemetry_ble_status_cb_t` 与 `telemetry_service_set_ble_status_cb()`，`main/app_main.c` 注入 `ble_gateway_update_status`。
  2. `main/telemetry_service.c::mqtt_upload_task`（Core 0）新增 `push_ble_status_snapshot()`，同步补齐 `last_ui_telemetry.quality_mask` 更新，采集温湿度/光照/质量掩码、Wi-Fi/MQTT 连接态、继电器、`cache_pending`、`heap_caps_get_free_size(MALLOC_CAP_INTERNAL)` 与无锁 OTA 状态字符串。
  3. 通过 `ble_crit_track_t` 跟踪 Wi-Fi/MQTT 连接态、继电器与 OTA 状态变化：发生跃迁立即以 `critical=true` 穿透限流推送；否则仅在有新采样/回放更新时以 `critical=false` 走周期合并限流推送。
- **备选方案与取舍（Why Not）**：放弃在 Core 1 `sensor_poll_task` 中直接调用 `ble_gateway_update_status()`，将全部 BLE 状态组装与锁操作收敛于 Core 0 `mqtt_upload_task`，守住 Core 1 采样实时性。
- **兼容性与不变量核对**：守住不变量 #1/#4/#5/#6；`CONFIG_GATEWAY_BLE_ENABLE=n` 时回调为空桩零开销；`ai-workflow/STATES.md` 已同步更新。

## 4. 前后效果与数据对比
| 维度 / 指标 | 改动前 (Before) | 改动后 (After) | 数据来源 / 验证条件 |
|---|---|---|---|
| BLE `Device Status` 数据源 | 未接入实时遥测与关键状态跃迁推送 | Core 0 周期合并推送 + Wi-Fi/MQTT/继电器/OTA 跃迁高优先级穿透 | 代码核对 + 双配置构建（真机验证归口 4.4） |
| 宿主机全量单测 | 37/37 PASS | 37/37 PASS | `python -m unittest discover -s tests -v` |
| `default + ble` 固件体积 | `0x1b1af0` 字节（32% 空闲） | `0x1b1df0` 字节（32% 空闲，零新增警告） | `idf.py -B build_ble -D SDKCONFIG=build_ble/sdkconfig build` |

## 5. 验证证据与防回归
- **守护测试**：`tests/test_c_host_suite.py`（`ble_notify_sched` 周期合并与关键事件穿透单测）、`tests/test_ai_workflow_sync.py`
- **交付验证**：宿主机全量单测 `PASS:UNIT`（37/37）；`default` 与 `default + ble` 双配置 `idf.py build` `PASS:BUILD`（零新增警告）；Wokwi 与真机共存验收归口 4.4 Checkpoint。
- **衍生沉淀**：无。
