# 项目状态机与契约库 (STATES.md) v4.5

> Step 1 只读下方索引，命中模块再读对应登记块。只记录本项目真实存在的状态机、生命周期、错误码、跨模块契约。复杂模式参考 `examples/STATES_EXAMPLE.md`（范例，非本项目契约）。
> 状态/错误码增删改名或语义变化时，本文件登记块与索引**与代码同一批修改**（CORE Step 4.2），否则交付阻断。
> 契约的正确性由“守护测试 / 验证方式”证明，本文件不单独标注 PASS；新增契约须同时指明守护测试，没有自动化测试则明确标“无自动化（需手工验收）”。

## 索引

| 模块 | 状态所有者 | 守护测试 / 验证方式 | 最近变更 |
|---|---|---|---|
| `net_mqtt` (QoS0 实时直发、QoS1 PUBACK & 下行订阅) | `components/net_mqtt/net_mqtt.c` | 无自动化（`idf.py build` + Wokwi/MQTTX 手工验收） | dual-channel-telemetry / 2026-11-29 |
| `app_main` (双通道遥测、下行指令与 OTA 自检) | `main/app_main.c` | `tests/test_dual_channel_payload.py` + `idf.py build` + Wokwi/MQTT 手工验收 | dual-channel-telemetry / 2026-11-29 |
| `edge_config` (NVS 参数与 `boot_id` 持久化) | `components/edge_storage/edge_storage.c` | 无自动化（`idf.py build` + Wokwi/MQTTX 手工验收） | dual-channel-telemetry / 2026-11-29 |
| `edge_cache` (NOR Flash 环形缓存 v2) | `components/edge_storage/edge_storage.c` | `tests/test_cache_ring_recovery.py`（宿主机 `unittest`） | cache-wrap-fix / 2026-11-23 |
| `edge_ota` (双分区 OTA 与防变砖回滚) | `components/edge_ota/edge_ota.c` | 无自动化（`idf.py build` + Wokwi/MQTT 手工验收） | dual-ota-rollback / 2026-11-25 |

## 登记块

### 模块: `net_mqtt` (QoS0 实时直发、QoS1 PUBACK & 下行订阅)
- Owner: `components/net_mqtt/net_mqtt.c`（单例 `s_mqtt_client` + `s_pub_mutex` + `s_puback_sem` + `s_puback_lock`）
- States: `IDLE`(未发布/无 in-flight `s_pending_msg_id == -1`) `IN_FLIGHT`(等待匹配 `msg_id` 的 `MQTT_EVENT_PUBLISHED`) `ABORTED`(断连/错误/模拟断网提前唤醒)
- 并发/防重/取消/幂等: `net_mqtt_publish_qos0()` 绕开 `s_pub_mutex` 非阻塞直发实时快照；`net_mqtt_publish_qos1_sync()` 由 `s_pub_mutex` 序列化，`s_puback_lock` 临界区配合 `s_last_puback_msg_id` 防止 `publish()` 返回前已收到 PUBACK 导致的唤醒丢失。
- 恢复: `MQTT_EVENT_DISCONNECTED` / `MQTT_EVENT_ERROR` / `net_mqtt_set_sim_offline(true)` 立即调用 `abort_pending_puback()` 释放等待方；重连进入 `MQTT_EVENT_CONNECTED` 时自动 QoS1 续订 `s_cmd_topic`。
- 跃迁: `IDLE` + `publish_qos1_sync` -> `IN_FLIGHT`；`IN_FLIGHT` + `MQTT_EVENT_PUBLISHED(msg_id匹配)` -> `IDLE`(`ESP_OK`)；`IN_FLIGHT` + `DISCONNECTED/SIM_OFFLINE` -> `IDLE`(`ESP_ERR_INVALID_STATE`)；`IN_FLIGHT` + `ERROR` -> `IDLE`(`ESP_FAIL`)；`IN_FLIGHT` + 超时 -> `IDLE`(`ESP_ERR_TIMEOUT`)；`publish_qos0` 无状态切换直接返回入队结果
- 错误码: `ESP_ERR_INVALID_ARG`: 空指针或 `timeout_ms==0`；`ESP_ERR_INVALID_STATE`: 未联网/模拟断网/等待期间断连；`ESP_ERR_TIMEOUT`: 获取锁或等待 PUBACK 超时；`ESP_FAIL`: `esp_mqtt_client_publish` 入队失败或 MQTT 错误

### 模块: `app_main` (双通道遥测、下行指令与 OTA 自检)
- Owner: `main/app_main.c`（`s_live_queue` 深度 1 覆写、`s_history_queue` 深度 16 FIFO、`s_cmd_queue` 深度 4 / 384B；Core 0 `mqtt_live_task` + `mqtt_upload_task`）
- States: 每次采样生成同源 `(boot_id, seq)`：实时通道经 `mqtt_live_task` 非阻塞 QoS0 发往 `CONFIG_GATEWAY_MQTT_LIVE_TOPIC`（不写 Flash）；历史通道在断网或 `edge_cache_has_data()` 为真时统一入 Flash 队尾保持严格 FIFO，仅在 `net_mqtt_publish_qos1_sync(CONFIG_GATEWAY_MQTT_HISTORY_TOPIC, ...) == ESP_OK` 时执行 `edge_cache_ack()`（At-Least-Once）。上电若为 `PENDING_VERIFY`，由 `check_ota_self_test()` 监控 `s_sensor_task_alive && s_mqtt_task_alive && s_live_task_alive && net_mqtt_is_wifi_connected()`。
- 并发/防重/取消/幂等: `sensor_poll_task` 非阻塞写 `s_live_queue`（覆写）与 `s_history_queue`（队满丢弃并记 `GW_LOG_WARN`）；`on_mqtt_cmd` 回调非阻塞 `xQueueSend(..., 0)` 解耦；三任务均接入 TWDT(20s) 分片喂狗；`s_ota_self_test_done` 保证自检确认/超时回滚单次执行。
- 恢复: 非法 JSON / 未知 `cmd` / 参数越界不崩溃，回传 `{"ok":false,"err":"..."}` 并写 `syslog`；`reboot`/`rollback` 先同步发回执再延迟 500ms 重启/回滚；自检超 `CONFIG_GATEWAY_OTA_SELF_TEST_TIMEOUT_S` 未通过触发回滚重启。
- 跃迁: `MQTT_EVENT_DATA` -> `s_cmd_queue` -> `handle_single_command` -> `publish_cmd_ack(CONFIG_GATEWAY_MQTT_ACK_TOPIC)`；`ota` 异步完成后经 `on_ota_done` 上报 `cmd:"ota_result"`。
- 错误码: JSON 回执 `err` 字段：`invalid_json`、`missing_cmd`、`interval_out_of_range`、`invalid_relay_state`、`unknown_cmd`、`nvs_save_failed`、`missing_url`、`invalid_url`、`ota_busy`、`ota_start_failed`、`no_rollback_partition` 或 Modbus/OTA `esp_err_to_name()`

### 模块: `edge_config` (NVS 参数与 `boot_id` 持久化)
- Owner: `components/edge_storage/edge_storage.c`（配置命名空间 `"gw_cfg"` 受 `s_flash_mutex` 保护；启动计数命名空间 `"gw_sys"` 存 `boot_id`）
- States: `DEFAULTS`(首次启动/已执行 `factory_reset`) `PERSISTED`(已写入 NVS 并 `nvs_commit`)
- 并发/防重/取消/幂等: `edge_storage_init()` 幂等初始化 NVS 并将 `"gw_sys"/"boot_id"` 单调加 1；`edge_config_save()` 仅在值发生变化时写入并提交，降低 Flash 磨损。
- 恢复: `ESP_ERR_NVS_NO_FREE_PAGES`/`ESP_ERR_NVS_NEW_VERSION_FOUND` 自动擦除重建；`ESP_ERR_NVS_NOT_FOUND` 或非法范围自动回退默认值（`1000ms`、`relay=0`）；`factory_reset` 仅擦除 `"gw_cfg"`，不重置 `"gw_sys"` 的 `boot_id`。
- 跃迁: `DEFAULTS` + `edge_config_save` -> `PERSISTED`；`PERSISTED` + `edge_config_reset` -> `DEFAULTS`
- 错误码: `ESP_ERR_INVALID_ARG`(参数越界或空指针)、`ESP_ERR_INVALID_STATE`(未初始化)、底层 NVS 错误码；写失败时 `app_main` 返回 `cmd_ack` `err:"nvs_save_failed"` 并写 `GW_LOG_ERROR`

### 模块: `edge_cache` (NOR Flash 环形缓存 v2)
- Owner: `components/edge_storage/edge_storage.c`（自定义 `cache` 分区，`128B` 定长槽位，`s_flash_mutex` 保护）
- States: `EMPTY`(`pending==0`) `ACTIVE`(`0 < pending < max_slots`) `FULL`(`pending == max_slots`，允许 `read_off == write_off`)
- 并发/防重/取消/幂等: 全接口受 `s_flash_mutex` 保护；逻辑删除通过 NOR 1→0 位清零（`0x5A5AA5A6` → `0x5A5AA500`）避免擦除；判空以 `s_cache_pending_cnt == 0` 为唯一判据。
- 恢复: `scan_cache_partition()` 全分区扫描有效/已发记录的 `seq_id`：`max_seq` 定位 `write_off = (max_seq_off + 128) % size`（遇半写脏槽则对齐到下一扇区），`min_valid_seq` 定位最老未补传队头 `read_off`，彻底解决掉电回绕乱序。
- 跃迁: `EMPTY` + `push` -> `ACTIVE`；`ACTIVE` + 写满 -> `FULL`；`FULL` + `push` -> 擦除最老扇区并推进 `read_off`；`peek` 遇 `SENT` 自动跳过
- 错误码: `ESP_ERR_NOT_FOUND`(队空)、`ESP_ERR_INVALID_CRC`(载荷 CRC 损坏并跳过)、`ESP_ERR_INVALID_STATE`(记录头非法并跳过)、`ESP_ERR_INVALID_ARG`(空指针/超长)

### 模块: `edge_ota` (双分区 OTA 与防变砖回滚)
- Owner: `components/edge_ota/edge_ota.c`（`s_ota_lock` 临界区保护 `s_ota_state`，独立任务 `edge_ota_task` Core 0 / 8KB 栈）
- States: 升级态 `IDLE`(空闲) `RUNNING`(下载写入目标槽) `REBOOTING`(校验通过准备重启)；镜像态由 Bootloader `otadata` 维护（`NEW` / `PENDING_VERIFY` / `VALID` / `INVALID` / `ABORTED`）
- 并发/防重/取消/幂等: `s_ota_lock` 原子防止并发重入 OTA；`edge_ota_confirm_valid()` 幂等（非 `PENDING_VERIFY` 直接返回 `ESP_OK`）；默认拦截同版本升级（`force=true` 可覆盖）。
- 恢复: 下载/镜像头/校验失败自动调用 `esp_https_ota_abort()` 并回到 `IDLE`，当前运行分区无损；新固件处于 `PENDING_VERIFY` 时若 Panic/看门狗复位或自检超时，Bootloader/应用自动回滚到上一有效槽位。
- 跃迁: `IDLE` + `edge_ota_start_async` -> `RUNNING`；`RUNNING` + `esp_https_ota_finish==ESP_OK` -> `REBOOTING` -> `esp_restart()`（新分区进入 `PENDING_VERIFY`）；`RUNNING` + 任意错误 -> `esp_https_ota_abort` -> `IDLE`；`PENDING_VERIFY` + `edge_ota_confirm_valid` -> `VALID`；`PENDING_VERIFY` + 崩溃/超时/`edge_ota_rollback_and_reboot` -> 回滚旧槽
- 错误码: `ESP_ERR_INVALID_ARG`(非 `http://`/`https://` URL 或超长)、`ESP_ERR_INVALID_STATE`(OTA 进行中)、`ESP_ERR_INVALID_VERSION`(同版本跳过)、`ESP_ERR_OTA_ROLLBACK_INVALID_STATE`(无有效回滚分区)、`ESP_ERR_OTA_VALIDATE_FAILED`(镜像校验失败)

## 登记模板（按需追加）

```markdown
### 模块: [名称]
- Owner: [文件路径/单例]
- States: `A`(说明) `B`(说明)
- 并发/防重/取消/幂等: [一句话]
- 恢复: [中断时如何还原]
- 跃迁: `A` + [触发] -> `B`；`A` + [失败] -> `FAIL`(`ERR_XXX`)
- 错误码: `ERR_XXX`: 触发条件；调用方/界面表现；日志级别
```

> 状态切片是实现依据，不是正确性证明；正确性仍由测试与运行证据证明。
