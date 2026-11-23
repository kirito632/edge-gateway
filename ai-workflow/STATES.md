# 项目状态机与契约库 (STATES.md) v4.0

> Step 1 只读下方索引，命中模块再读对应登记块。只记录本项目真实存在的状态机、生命周期、错误码、跨模块契约。复杂模式参考 `examples/STATES_EXAMPLE.md`（范例，非本项目契约）。
> 状态/错误码增删改名或语义变化时，必须同步更新本文件与索引，否则视为交付未完成。

## 索引

| 模块 | 状态所有者 | 任务/日期 | 最近验证 |
|---|---|---|---|
| `net_mqtt` (QoS1 PUBACK & 下行订阅) | `components/net_mqtt/net_mqtt.c` | mqtt-qos1-cmd / 2026-11-23 | `idf.py build` + Wokwi/MQTTX PASS |
| `app_main` (MQTT 下行指令与补传闭环) | `main/app_main.c` | mqtt-qos1-cmd / 2026-11-23 | `idf.py build` + Wokwi/MQTTX PASS |

## 登记块

### 模块: `net_mqtt` (QoS1 PUBACK & 下行订阅)
- Owner: `components/net_mqtt/net_mqtt.c`（单例 `s_mqtt_client` + `s_pub_mutex` + `s_puback_sem` + `s_puback_lock`）
- States: `IDLE`(未发布/无 in-flight `s_pending_msg_id == -1`) `IN_FLIGHT`(等待匹配 `msg_id` 的 `MQTT_EVENT_PUBLISHED`) `ABORTED`(断连/错误/模拟断网提前唤醒)
- 并发/防重/取消/幂等: `s_pub_mutex` 序列化同步 QoS1 发布；`s_puback_lock` 临界区配合 `s_last_puback_msg_id` 防止 `publish()` 返回前已收到 PUBACK 导致的唤醒丢失。
- 恢复: `MQTT_EVENT_DISCONNECTED` / `MQTT_EVENT_ERROR` / `net_mqtt_set_sim_offline(true)` 立即调用 `abort_pending_puback()` 释放等待方；重连进入 `MQTT_EVENT_CONNECTED` 时自动 QoS1 续订 `s_cmd_topic`。
- 跃迁: `IDLE` + `publish_qos1_sync` -> `IN_FLIGHT`；`IN_FLIGHT` + `MQTT_EVENT_PUBLISHED(msg_id匹配)` -> `IDLE`(`ESP_OK`)；`IN_FLIGHT` + `DISCONNECTED/SIM_OFFLINE` -> `IDLE`(`ESP_ERR_INVALID_STATE`)；`IN_FLIGHT` + `ERROR` -> `IDLE`(`ESP_FAIL`)；`IN_FLIGHT` + 超时 -> `IDLE`(`ESP_ERR_TIMEOUT`)
- 错误码: `ESP_ERR_INVALID_ARG`: 空指针或 `timeout_ms==0`；`ESP_ERR_INVALID_STATE`: 未联网/模拟断网/等待期间断连；`ESP_ERR_TIMEOUT`: 获取锁或等待 PUBACK 超时；`ESP_FAIL`: `esp_mqtt_client_publish` 入队失败或 MQTT 错误
- 最近验证: mqtt-qos1-cmd / 2026-11-23 / `idf.py build`

### 模块: `app_main` (MQTT 下行指令与补传闭环)
- Owner: `main/app_main.c`（`s_cmd_queue` 深度 4，`mqtt_upload_task` Core 0 消费）
- States: 补传仅在 `net_mqtt_publish_qos1_sync() == ESP_OK` 时执行 `edge_cache_ack()`；否则中止本轮并保留记录在 Flash `cache`（At-Least-Once 语义）。
- 并发/防重/取消/幂等: `on_mqtt_cmd` 回调非阻塞 `xQueueSend(..., 0)` 解耦，队满丢弃并记 `GW_LOG_WARN`；`sensor_poll_task` 按 ≤500ms 分片等待 `s_poll_interval_ms` 并喂狗。
- 恢复: 非法 JSON / 未知 `cmd` / 参数越界不崩溃，回传 `{"ok":false,"err":"..."}` 并写 `syslog`；`reboot` 先同步发回执再延迟 500ms 软重启。
- 跃迁: `MQTT_EVENT_DATA` -> `s_cmd_queue` -> `handle_single_command` -> `publish_cmd_ack(CONFIG_GATEWAY_MQTT_ACK_TOPIC)`
- 错误码: JSON 回执 `err` 字段：`invalid_json`、`missing_cmd`、`interval_out_of_range`、`invalid_relay_state`、`unknown_cmd` 或 Modbus `esp_err_to_name()`
- 最近验证: mqtt-qos1-cmd / 2026-11-23 / `idf.py build`

## 登记模板（按需追加）

```markdown
### 模块: [名称]
- Owner: [文件路径/单例]
- States: `A`(说明) `B`(说明)
- 并发/防重/取消/幂等: [一句话]
- 恢复: [中断时如何还原]
- 跃迁: `A` + [触发] -> `B`；`A` + [失败] -> `FAIL`(`ERR_XXX`)
- 错误码: `ERR_XXX`: 触发条件；调用方/界面表现；日志级别
- 最近验证: [task_id / 日期 / 用例ID]
```

> 状态切片是实现依据，不是正确性证明；正确性仍由测试与运行证据证明。
