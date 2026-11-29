# Implementation Plan: esp32-s3-edge-gateway v1.0 (Baseline Gateway)

> **Status**: `Completed (Frozen)`
> **Architecture Reference**: [../../docs/freertos-dual-core-architecture.md](../../docs/freertos-dual-core-architecture.md)

## Goals & Traceability Index

- **G1 (Dual-Core & Watchdog Safety)**: Core 1 负责 `sensor_poll` 与 LVGL UI，Core 0 负责 `mqtt_upload`、离线补传与异步 OTA，阻塞等待分片喂狗（关联 `AGENTS.md` 不变量 #1）。
- **G2 (Crash-Safe Storage & NVS Wear Protection)**: `cache`/`syslog` 1MB NOR Flash 环形缓存 v2（1→0 位清零、掉电回绕 `seq_id` 恢复）与 NVS `"gw_cfg"` 脏写保护（关联不变量 #2, #3）。
- **G3 (At-Least-Once MQTT & Downlink)**: QoS1 同步 PUBACK 确认后再 `edge_cache_ack()`，下行指令经 `s_cmd_queue` + `cJSON` 解耦回执（关联不变量 #4）。
- **G4 (Dual-OTA Anti-Brick Rollback)**: 双 2.5MB OTA 槽位 + `PENDING_VERIFY` 双核心跳与 Wi-Fi 自检确认/超时回滚（关联不变量 #5, #6）。

---

## Tasks (Frozen Historical Baseline)

- [x] 1. 双核调度、Modbus RTU 采集与 LVGL ILI9341 界面 (`M1`: `G1`)
  - [x] 1.1 建立双核任务分工（`sensor_poll` / `mqtt_upload`）、队列解耦与 20s TWDT 分片喂狗
  - [x] 1.2 实现 `modbus_rtu`（CRC16、RS485 收发及 `SIMULATE_SENSOR` 模拟采集）与 `gateway_ui`（ILI9341 主页/日志页与 10s 空闲息屏）

- [x] 2. NOR Flash 环形缓存 v2 与 NVS 参数持久化 (`M2`: `G2`)
  - [x] 2.1 实现 `edge_storage` 自定义 `cache`/`syslog` 分区环形缓存（`cache_entry_t` v2、1→0 逻辑删除、`seq_id` 全分区冷启动恢复）
  - [x] 2.2 补齐宿主机边界恢复单测 `tests/test_cache_ring_recovery.py`（6 条核心用例）与 NVS `"gw_cfg"` 变化检测写入

- [x] 3. MQTT QoS1 At-Least-Once 补传与下行指令闭环 (`M3`: `G3`)
  - [x] 3.1 实现 `net_mqtt_publish_qos1_sync`（PUBACK 信号量 + `s_last_puback_msg_id` 竞态保护）与断网自动重连续订
  - [x] 3.2 实现 `s_cmd_queue` + `cJSON` 下行指令分发与 `cmd_ack` 回执闭环

- [x] 4. 双分区 OTA 异步升级与防变砖回滚 (`M4`: `G4`)
  - [x] 4.1 配置 `partitions.csv` 双 2.5MB OTA 槽位与 `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y`
  - [x] 4.2 实现 `edge_ota` 异步升级与上电 `PENDING_VERIFY` 双核心跳 + Wi-Fi 自检确认/超时自动回滚
