# 紧凑二进制缓存 v3、冷启动索引扫描与批量补传 (v1.1 Task 4.1–4.3)

- **日期**：2026-11-30
- **类型**：`perf`
- **关联任务**：`.ai-tasks/20261130-m4-compact-cache-v3-batch/task.md`（`specs/v1.1/tasks.md` `4.1`–`4.3`）
- **涉及模块/文件**：`components/edge_storage/*`、`components/modbus_rtu/*`、`components/net_mqtt/net_mqtt.c`、`main/Kconfig.projbuild`、`sdkconfig.defaults`、`main/app_main.c`、`tests/*`、`ai-workflow/STATES.md`
- **标签**：`#edge_cache` `#v3` `#cold-boot` `#batch-backfill` `#mqtt` `#m4`

## 1. 问题 / 需求背景
- **现象或目标**：引入紧凑二进制缓存格式 v3（`32B` 槽位）、扇区头索引冷启动扫描、v2/OTA `PENDING_VERIFY` 无损兼容迁移、`edge_cache_peek_batch()` / `edge_cache_ack_n()` 批量补传、`net_mqtt_publish_qos0()` 非阻塞入队，以及传感器在线质量字段 `"q"`。
- **为何判定为问题 / 必要性**：v2 `128B` JSON 槽位单分区仅存 8,192 条且长字段逼近 108B 上限；冷启动需全盘扫描 1MB Flash；停等式补传每 RTT 仅确认 1 条；`esp_mqtt_client_publish()` 在 QoS0 通道拥塞时可能阻塞 `mqtt_live_task`。

## 2. 现状与约束分析
- **排查链路**：核对 `edge_storage.c::scan_cache_partition`、`app_main.c::mqtt_upload_task`、`net_mqtt.c::net_mqtt_publish_qos0` 与 ESP-IDF v5.4 `mqtt_client.c::esp_mqtt_client_enqueue` 源码（发现 `qos=0` 时必须传 `store=true` 才会真正入 outbox，否则返回 `-1`）。
- **核心瓶颈**：128B JSON 槽位利用率低、全盘逐槽细扫 I/O 过高（1,048,576 B）、停等补传吞吐受限于 RTT，以及跨格式升级时的 OTA 回滚兼容性约束。

## 3. 解决方案与设计依据
- **核心改动思路**：
  1. `edge_storage.c` 新增 `32B` 紧凑结构 `cache_entry_v3_t`（`128` 槽/扇区，全分区 `32,768` 条），保留两阶段原子提交（`0x5A5AA5B6`）与 `1 -> 0` 位清零确认（`0x5A5AA5B0`，与 v2 `0x5A5AA500` 严格区分）；
  2. `scan_cache_partition()` 先扫描 256 个扇区首 32B 头部（8KB），再仅细扫尾扇区与最新 `SENT` 候选扇区；
  3. 冷启动检测到未排空 v2 或 `esp_ota_get_state_partition() == ESP_OTA_IMG_PENDING_VERIFY` 时保持 v2 兼容模式，待 v2 排空且固件 VALID 后在下一扇区边界切换至 v3；
  4. 新增 `edge_cache_push_record()`、`edge_cache_peek_batch()`、`edge_cache_ack_n()` 与 `CONFIG_GATEWAY_HISTORY_BATCH_SIZE`（默认 `1` 保持单对象契约，`>1` 打包 JSON 数组单次 QoS1 发布并在 PUBACK 后一次性确认）；
  5. `modbus_rtu` 新增 `modbus_get_quality_mask()`（遥测 JSON 附加 `"q"`）；`net_mqtt_publish_qos0()` 改用 `esp_mqtt_client_enqueue(..., store=true)`。
- **设计依据**：严守 `AGENTS.md` 不变量 #2（NOR `1 -> 0` 位清零与 `pending_cnt == 0` 判空）、#4（At-Least-Once PUBACK 后才 ACK）与 #5（`PENDING_VERIFY` 防回滚兼容）。
- **备选方案与取舍（Why Not）**：放弃原地 v2→v3 转换与滑动窗口多条在途补传（详见 `specs/v1.1/design.md §3`）。
- **兼容性与不变量核对**：`CONFIG_GATEWAY_HISTORY_BATCH_SIZE=1` 默认值向后兼容 v1.0 云端解析器；`ai-workflow/STATES.md` 已同步更新。

## 4. 前后效果与数据对比
| 维度 / 指标 | 改动前 (Before / v2) | 改动后 (After / v3) | 数据来源 / 验证条件 |
|---|---|---|---|
| 单分区缓存容量 | `8,192` 条（128B/槽，32 槽/扇区） | `32,768` 条（32B/槽，128 槽/扇区，4x） | `edge_storage.c` 编译期 `_Static_assert` |
| 300 条写入擦除次数 | `10` 次扇区擦除 | `3` 次扇区擦除 | `test_cache_v3_compact_capacity_and_batch_fifo` |
| 冷启动扫描读取字节 | `1,048,576 B`（全分区 1MB） | `<= 16KB`（空盘）/ `<= 20KB`（含 284 条跨扇区） | `edge_cache_last_scan_bytes()` 宿主机 C 实测 |
| 固件体积 (`esp32_s3_edge_gateway.bin`) | `0x164290` bytes（44% free） | `0x1650e0` bytes（44% free） | `idf.py build`（`+0xe50` / +3.6KB，零新增警告） |

## 5. 验证证据与防回归
- **守护测试**：`tests/host_c/test_host_runner.c::test_cache_v3_compact_capacity_and_batch_fifo`、`test_cache_v2_to_v3_upgrade_and_pending_verify_guard`；`tests/test_dual_channel_payload.py::TestDualChannelTelemetry::test_telemetry_json_with_quality_fits_in_mqtt_128b_buf`
- **交付验证**：
  - `python -m unittest discover -s tests -v`（`HOST_CC=D:\w64devkit\w64devkit\bin\gcc.exe`）：`PASS`（`Ran 22 tests in 1.708s`, `OK`，含 10 组 C 单测）
  - `idf.py reconfigure; idf.py build`：`PASS`（exit 0，`0x1650e0` bytes，零新增警告）
  - Wokwi CLI 仿真：`wokwi-cli --timeout 20000 .` 跑通启动、联网、`Live MQTT QoS0 OK` 与 `History MQTT PUBACK OK`（均含 `"q":3`），1000ms 节拍稳定且无 TWDT 复位
- **衍生沉淀**：无
