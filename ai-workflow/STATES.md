# 项目状态机与契约库 (STATES.md) v4.5

> Step 1 只读下方索引，命中模块再读对应登记块。只记录本项目真实存在的状态机、生命周期、错误码、跨模块契约。复杂模式参考 `examples/STATES_EXAMPLE.md`（范例，非本项目契约）。
> 状态/错误码增删改名或语义变化时，本文件登记块与索引**与代码同一批修改**（CORE Step 4.2），否则交付阻断。
> 契约的正确性由“守护测试 / 验证方式”证明，本文件不单独标注 PASS；新增契约须同时指明守护测试，没有自动化测试则明确标“无自动化（需手工验收）”。

## 索引

| 模块 | 状态所有者 | 守护测试 / 验证方式 | 最近变更 |
|---|---|---|---|
| `net_mqtt` (QoS0/QoS1 异步入队、16 槽 PUBACK 环形匹配、SNTP 与 MQTTS) | `components/net_mqtt/net_mqtt.c` | `tests/test_c_host_suite.py` + `idf.py build` + Wokwi/MQTTX 手工验收 | v1.3-m2-mqtt-cmd / 2026-12-04 |
| `cmd_auth` (下行指令 HMAC-SHA256 与防重放鉴权) | `main/cmd_auth.c` | `tests/test_cmd_auth.py` + 双配置 `idf.py build` | v1.3-m2-mqtt-cmd / 2026-12-04 |
| `app_main` (双通道遥测、独立高优先级 `cmd_task`、OTA 自检与运行时诊断) | `main/app_main.c` | `tests/test_dual_channel_payload.py` + `tests/test_cmd_auth.py` + `tests/test_partition_layout.py` + `idf.py build` | v1.3-m2-mqtt-cmd / 2026-12-04 |
| `gateway_ui` (ILI9341 LVGL 双页展示、两阶段无锁嵌套刷新与 10s 息屏) | `components/gateway_ui/gateway_ui.c` | `idf.py build` + Wokwi ILI9341/四键手工验收 | v1.3-m1-lock-ui / 2026-12-04 |
| `modbus_rtu` (RS485 半双工互斥、离线从站退避与在线质量掩码) | `components/modbus_rtu/modbus_rtu.c` | `tests/test_modbus_protocol.py` + `tests/test_c_host_suite.py` + `idf.py build` | v1.3-m3-modbus-backoff / 2026-12-05 |
| `edge_config` (NVS 参数与 `boot_id` 持久化) | `components/edge_storage/edge_config.c` | `tests/test_c_host_suite.py` + `idf.py build` | v1.3-m1-lock-ui / 2026-12-04 |
| `edge_cache` (NOR Flash 紧凑缓存 v3、独立锁与无锁原子统计) | `components/edge_storage/edge_storage.c` | `tests/test_c_host_suite.py` | v1.3-m1-lock-ui / 2026-12-04 |
| `edge_syslog` (NOR Flash 异步环形日志 v2、独立锁与原子在途刷盘) | `components/edge_storage/edge_syslog.c` | `tests/test_c_host_suite.py` + `idf.py build` | v1.3-m1-lock-ui / 2026-12-04 |
| `edge_ota` (双分区 OTA、防降级与防变砖回滚) | `components/edge_ota/edge_ota.c` | `tests/test_cmd_auth.py` + 双配置 `idf.py build` + Wokwi/MQTT 手工验收 | m5-auth-tls-ota / 2026-11-30 |

## 登记块

### 模块: `net_mqtt` (QoS0/QoS1 异步入队、16 槽 PUBACK 环形匹配、SNTP 与 MQTTS)
- Owner: `components/net_mqtt/net_mqtt.c`（单例 `s_mqtt_client` + `s_pub_mutex` + `s_puback_sem` + `s_puback_lock` + 16 槽 `s_puback_ring` + `s_broker_ack_seen` + `esp_netif_sntp`）
- States: `IDLE`(未发布/无 in-flight `s_pending_msg_id == -1`) `IN_FLIGHT`(等待匹配 `msg_id` 的 `MQTT_EVENT_PUBLISHED`) `ABORTED`(断连/错误/模拟断网提前唤醒)；另维护 SNTP 对时状态（`net_mqtt_is_time_synced()`）与 Broker 交互确认标记（`net_mqtt_has_broker_ack()`）。
- 并发/防重/取消/幂等: `net_mqtt_publish_qos0()` 与 `net_mqtt_publish()`（QoS1）均使用 `esp_mqtt_client_enqueue(..., store=true)` 绕开 `s_pub_mutex` 非阻塞入队；`net_mqtt_publish_qos1_sync()` 由 `s_pub_mutex` 序列化，发起新一轮同步发布前清空 16 槽 `s_puback_ring`，`s_puback_lock` 临界区内精确记录并消费 `msg_id`，彻底防止并发异步 QoS1 或超时迟到 PUBACK 覆写；识别 `mqtts://`/`wss://` 时自动挂载 `esp_crt_bundle_attach`；获 IP 后单次非阻塞启动 SNTP。
- 恢复: `MQTT_EVENT_DISCONNECTED` / `MQTT_EVENT_ERROR` / `WIFI_EVENT_STA_DISCONNECTED` / `net_mqtt_set_sim_offline(true)` 立即调用 `abort_pending_puback()` 并清零 `s_broker_ack_seen`；重连进入 `MQTT_EVENT_CONNECTED` 时自动 QoS1 续订 `s_cmd_topic`，收到 `MQTT_EVENT_SUBSCRIBED` 或 `MQTT_EVENT_PUBLISHED` 后置位 `s_broker_ack_seen`。
- 跃迁: `IDLE` + `publish_qos1_sync` -> `IN_FLIGHT`；`IN_FLIGHT` + `MQTT_EVENT_PUBLISHED(msg_id匹配)` -> `IDLE`(`ESP_OK`)；`IN_FLIGHT` + `DISCONNECTED/SIM_OFFLINE` -> `IDLE`(`ESP_ERR_INVALID_STATE`)；`IN_FLIGHT` + `ERROR` -> `IDLE`(`ESP_FAIL`)；`IN_FLIGHT` + 超时 -> `IDLE`(`ESP_ERR_TIMEOUT`)；`publish_qos0`/`publish` 无状态切换直接返回入队结果
- 错误码: `ESP_ERR_INVALID_ARG`: 空指针或 `timeout_ms==0`；`ESP_ERR_INVALID_STATE`: 未联网/模拟断网/等待期间断连；`ESP_ERR_TIMEOUT`: 获取锁或等待 PUBACK 超时；`ESP_FAIL`: `esp_mqtt_client_publish`/`enqueue` 入队失败或 MQTT 错误

### 模块: `cmd_auth` (下行指令 HMAC-SHA256 与防重放鉴权)
- Owner: `main/cmd_auth.c`（只读 NVS `"gw_sec"/"cmd_hmac_key"` 密钥缓存 + 16 槽位 `nonce` 环形防重放表）
- States: `DEV_BYPASS`(`CONFIG_GATEWAY_CMD_AUTH_REQUIRED=n` 且无 `sig` 字段放行；有 `sig` 仍强制校验) `STRICT_ENFORCED`(`CONFIG_GATEWAY_CMD_AUTH_REQUIRED=y` 全量验签)
- 并发/防重/取消/幂等: 仅在 Core 0 独立高优先级 `cmd_task` 单线程消费 `s_cmd_queue` 时调用；按排序键规范化 JSON（排除 `sig`）计算 `mbedtls_md_hmac(SHA256)` 并常量时间比对；仅在验签通过后写入 `nonce` 防重放环，防止伪造包污染缓存；日志禁止输出密钥或摘要原文。
- 恢复: SNTP 未对时时平稳退化使用单调运行时间校验 `ts` 时间窗；密钥缺失不崩溃，仅在需验签时拒绝并返回 `"auth_key_missing"`。
- 跃迁: 收到指令 JSON -> 校验密钥/必填字段 -> 校验时间窗 -> 校验 `nonce` 重放 -> 校验 HMAC-SHA256 -> 记录 `nonce` 放行或返回错误码
- 错误码: `auth_key_missing`(NVS 未灌装密钥)、`auth_missing`(缺少 `ts`/`nonce`/`sig`)、`auth_expired`(超出时间窗)、`auth_replay`(`nonce` 重放)、`auth_invalid_sig`(签名格式或 HMAC 校验失败)

### 模块: `app_main` (双通道遥测、独立高优先级 `cmd_task`、OTA 自检与运行时诊断)
- Owner: `main/app_main.c`（`s_live_queue` 深度 1 覆写、`s_history_queue` 深度 64 FIFO、`s_cmd_queue` 深度 16 / 384B；Core 0 独立高优先级 `cmd_task` prio 5 + `mqtt_live_task` prio 4 + `mqtt_upload_task` prio 4；`_Atomic uint32_t s_mqtt_pub_cnt`；复位原因与任务句柄诊断）
- States: 每次采样生成同源 `(boot_id, seq)` 与传感器质量掩码 `"q"`：实时通道经 `mqtt_live_task` 非阻塞 QoS0 发往 `CONFIG_GATEWAY_MQTT_LIVE_TOPIC`；历史通道在断网或 `edge_cache_has_data()` 为真时经 `edge_cache_push_record()` 入 Flash 队尾；补传时按 `CONFIG_GATEWAY_HISTORY_BATCH_SIZE`（默认 `1` 保持单对象 JSON，`>1` 打包 JSON 数组）单次 QoS1 发布，仅在 PUBACK 后执行 `edge_cache_ack_n()`（v2 兼容期每轮外循环最多补传 1 条）。上电记录 `esp_reset_reason()` 至 `syslog` 并探测 `coredump` 分区；若为 `PENDING_VERIFY`，由 `ota_self_test_tick()` 监控四核心任务（`sensor_poll`、`mqtt_live`、`mqtt_upload`、`cmd_task`）心跳 + Wi-Fi + MQTT 连接 + Broker ACK（`net_mqtt_has_broker_ack()`）全部通过后确认有效。
- 并发/防重/取消/幂等: `sensor_poll_task` 按绝对唤醒时刻推进采样节拍（`<= 500ms` 分片喂狗并响应 `s_poll_interval_ms` 动态调小），非阻塞写 `s_live_queue`（覆写）与 `s_history_queue`（深度 64，队满丢弃并记 `GW_LOG_WARN` + 累加 `s_cache_drop_cnt`）；`mqtt_upload_task` 在线无积压路径每轮外循环最多执行 1 次同步 `net_mqtt_publish_qos1_sync()` 即让回外循环避免饿死自检与 UI（离线/有积压仍连续吸干入 Flash）；`on_mqtt_cmd` 回调非阻塞 `xQueueSend(..., 0)` 解耦至独立 `cmd_task`（Core 0 prio 5, 5120B, `<= 500ms` 喂 TWDT）；常规 `cmd_ack` 与 `ota_result` 走异步 QoS1 `net_mqtt_publish()` 脱离 `s_pub_mutex`，`reboot`/`rollback` 显式保留同步 `net_mqtt_publish_qos1_sync()`；`get_status` 向后兼容返回 `reset_reason`、`min_free_heap`、`coredump_part` 与含 `cmd_task` 的各常驻任务 `stack_hwm`；各常驻任务均接入 TWDT(20s) 分片喂狗；`s_ota_self_test_done` 保证自检确认/超时回滚单次执行。
- 恢复: 非法 JSON / 鉴权失败 / 未知 `cmd` / 参数越界不崩溃，回传 `{"ok":false,"err":"..."}` 并写脱敏 `syslog`；旧分区表经 OTA 升级缺少 `coredump` 分区时仅告警不崩溃；`reboot`/`rollback` 先同步等 PUBACK 发回执再延迟 500ms 并 `edge_syslog_flush(1000)` 后重启/回滚；自检超 `CONFIG_GATEWAY_OTA_SELF_TEST_TIMEOUT_S` 未通过触发回滚重启。
- 跃迁: `MQTT_EVENT_DATA` -> `s_cmd_queue` -> `cmd_task` -> `cmd_auth_verify` -> `handle_single_command` -> 异步 `cmd_handler_publish_ack()`（`reboot`/`rollback` 同步 `cmd_handler_publish_ack_sync()`）；`ota` 异步完成后经 `on_ota_done` 上报 `cmd:"ota_result"`。
- 错误码: JSON 回执 `err` 字段：`invalid_json`、`auth_key_missing`、`auth_missing`、`auth_expired`、`auth_replay`、`auth_invalid_sig`、`missing_cmd`、`interval_out_of_range`、`invalid_relay_state`、`unknown_cmd`、`nvs_save_failed`、`missing_url`、`invalid_url`、`pending_verify`、`ota_busy`、`ota_start_failed`、`same_version`、`downgrade_rejected`、`no_rollback_partition` 或 Modbus/OTA `esp_err_to_name()`

### 模块: `gateway_ui` (ILI9341 LVGL 双页展示、两阶段无锁嵌套刷新与 10s 息屏)
- Owner: `components/gateway_ui/gateway_ui.c`（板级驱动 `ui_bsp.c`、主监控页 `ui_screen_main.c`、Syslog 页 `ui_screen_syslog.c`；Core 1 `esp_lvgl_port` 任务 + `ui_ctrl` 任务 + `s_state_mutex` + 脏检查渲染缓存；通过快照 `gateway_ui_state_t` 与 `gateway_ui_toggle_sim_offline_cb_t` 与网络层完全解耦）
- States: `AWAKE_MAIN`(主监控页) `AWAKE_SYSLOG`(Syslog 倒序分页) `SLEEP`(10s 无操作黑屏+关背光/显示)
- 并发/防重/取消/幂等: 4 颗物理按键（`NET=4, PAGE=5, UP=6, DN=7`）配置 `GPIO_INTR_NEGEDGE`，`IRAM_ATTR` ISR 仅发 `xTaskNotifyFromISR` 轻量通知至 Core 1 `ui_ctrl` 任务并做 40ms 软件消抖；`s_state_mutex` 保护状态快照与回调指针，保持 `lvgl_port_lock -> s_state_mutex` 锁顺序；Syslog 页严格采用两阶段刷新（先在 `lvgl_port_lock` 外调用 `ui_screen_syslog_fetch_snapshot()` 读 Flash 日志至局部快照，再持 `lvgl_port_lock` 调用 `ui_screen_syslog_render_locked()` 脏检查渲染），彻底消除 LVGL 锁与 Flash 锁嵌套；`gateway_ui_wake()` 幂等。
- 恢复: 开启 `CONFIG_GATEWAY_LCD_DOUBLE_BUFFER` 时先检查内部 DMA RAM 最大连续空闲块，不足则告警并自动降级为单缓冲；息屏后任意按键或 `gateway_ui_wake()` 立即点亮显示与背光并恢复原页面；超过 `CONFIG_GATEWAY_SCREEN_SLEEP_SEC` 无操作自动息屏。
- 跃迁: `AWAKE_MAIN`/`AWAKE_SYSLOG` + 空闲超时 `10s` -> `SLEEP`；`SLEEP` + 任意按键/唤醒 -> 原页唤醒；`AWAKE_MAIN` <-> `AWAKE_SYSLOG`(`PAGE` 键)
- 错误码: `ESP_ERR_NO_MEM`(`s_state_mutex` 创建失败)；`ESP_FAIL`(`lvgl_port_add_disp` 失败)；`ESP_ERR_INVALID_STATE`(面板未初始化调用 `ui_bsp_panel_disp_on_off`)

### 模块: `edge_config` (NVS 参数与 `boot_id` 持久化)
- Owner: `components/edge_storage/edge_config.c`（配置命名空间 `"gw_cfg"` 受独立 `s_cfg_mutex` 保护，与 `s_cache_mutex`/`s_syslog_mutex` 完全解耦；启动计数命名空间 `"gw_sys"` 由 `edge_storage.c` 存 `boot_id`）
- States: `DEFAULTS`(首次启动/已执行 `factory_reset`) `PERSISTED`(已写入 NVS 并 `nvs_commit`)
- 并发/防重/取消/幂等: `edge_storage_init()` 幂等初始化 NVS 并将 `"gw_sys"/"boot_id"` 单调加 1；`edge_config_save()` 仅在值发生变化时写入并提交，降低 Flash 磨损。
- 恢复: `ESP_ERR_NVS_NO_FREE_PAGES`/`ESP_ERR_NVS_NEW_VERSION_FOUND` 自动擦除重建；`ESP_ERR_NVS_NOT_FOUND` 或非法范围自动回退默认值（`1000ms`、`relay=0`）；`factory_reset` 仅擦除 `"gw_cfg"`，不重置 `"gw_sys"` 的 `boot_id`。
- 跃迁: `DEFAULTS` + `edge_config_save` -> `PERSISTED`；`PERSISTED` + `edge_config_reset` -> `DEFAULTS`
- 错误码: `ESP_ERR_INVALID_ARG`(参数越界或空指针)、`ESP_ERR_INVALID_STATE`(未初始化)、底层 NVS 错误码；写失败时 `app_main` 返回 `cmd_ack` `err:"nvs_save_failed"` 并写 `GW_LOG_ERROR`

### 模块: `edge_cache` (NOR Flash 紧凑缓存 v3、独立锁与无锁原子统计)
- Owner: `components/edge_storage/edge_storage.c`（自定义 `cache` 分区，v3 为 `32B` 定长槽位 / `128` 槽每扇区，v2 为 `128B` 定长槽位，独立 `s_cache_mutex` 保护，与 `s_syslog_mutex` 严禁嵌套）
- States: `EMPTY`(`pending==0`) `ACTIVE`(`0 < pending < max_slots`) `FULL`(`pending == max_slots`)；运行模式分 `V2_COMPAT`（存在未排空 v2 或外部注入的 `PENDING_VERIFY`）与 `V3_COMPACT`（`edge_cache_is_v3_active()==true`）
- 并发/防重/取消/幂等: 写/读/确认接口受独立 `s_cache_mutex` 保护；`s_cache_pending_cnt`、`s_cache_total_pushed`、`s_cache_total_drained`、`s_cache_corrupt_cnt`、`s_cache_v3_active` 均采用 C11 `_Atomic`，所有只读统计与模式查询完全无锁；由调用方通过 `edge_storage_set_ota_pending_verify(bool)` 注入 OTA 待验证态（默认 `false`，不反向依赖 `app_update`）；v2/v3 均采用两阶段原子提交（先写体部再写 `0x5A5AA5A6`/`0x5A5AA5B6`），逻辑删除与坏槽位作废均通过 NOR 1→0 位清零（`0x5A5AA500`）；`edge_cache_peek_batch()` + `edge_cache_ack_n()` 支持批量 FIFO 读取与确认；判空以 `s_cache_pending_cnt == 0` 为唯一判据。
- 恢复: `scan_cache_partition()` 采用扇区头索引扫描（先读 256 个扇区首 32B，再仅细扫尾扇区与最新 `SENT` 候选扇区）恢复 `write_off`、`read_off` 与 `pending_count`；v2 排空且固件非 `PENDING_VERIFY` 后在下一扇区边界自动切至 v3。
- 跃迁: `EMPTY` + `push_record` -> `ACTIVE`；`ACTIVE` + 写满 -> `FULL`；`V2_COMPAT` + `pending==0 && !PENDING_VERIFY` -> `V3_COMPACT`
- 错误码: `ESP_ERR_NOT_FOUND`(队空)、`ESP_ERR_NOT_SUPPORTED`(`V2_COMPAT` 下调用 `peek_batch`)、`ESP_ERR_INVALID_CRC`(载荷 CRC 损坏并持久化作废)、`ESP_ERR_INVALID_STATE`(记录头非法)、`ESP_ERR_INVALID_SIZE`(调用方缓冲不足)、`ESP_ERR_INVALID_ARG`(空指针/超长)

### 模块: `edge_syslog` (NOR Flash 异步环形日志 v2、独立锁与原子在途刷盘)
- Owner: `components/edge_storage/edge_syslog.c`（自定义 `syslog` 分区，`64B` 定长槽位，`SYSLOG_MAGIC_V2=0xA55B` + 单调 `seq_id` + 截断 `boot_id_lo`；有界队列 `s_log_queue` 深度 `32` + Core 0 低优先级 `syslog_wr` 后台任务 + 独立 `s_syslog_mutex`，与 `s_cache_mutex` 严禁嵌套）
- States: `EMPTY`(`cnt==0`) `ACTIVE`(`!wrapped`) `WRAPPED`(`s_log_wrapped==true`)
- 并发/防重/取消/幂等: `s_log_valid_cnt`、`s_log_drop_cnt`、`s_log_inflight` 采用 C11 `_Atomic`，`edge_syslog_count()`/`edge_syslog_drop_count()` 完全无锁；`edge_syslog_write()` 先 `atomic_fetch_add(&s_log_inflight, 1)` 再非阻塞入队，队满立即 `atomic_fetch_sub(1)` 回滚并返回 `ESP_ERR_NO_MEM`；`syslog_wr` 每批最多写 8 条（每条写完立即 `atomic_fetch_sub(&s_log_inflight, 1)`）后释放 `s_syslog_mutex` 并喂 TWDT（`<=500ms`）；受控重启/回滚前调用 `edge_syslog_flush(timeout_ms)` 等待 `s_log_inflight == 0`（消除判空空窗）；旧版 `0xA55A` 条目冷启动安全忽略并在后续擦写回收。
- 恢复: `scan_syslog_partition()` 按全局最大有效 `seq_id` 定位 `s_log_write_off` 与 `s_log_wrapped`（整槽位非全 `0xFF` 脏槽对齐至下一扇区），消除满环停在扇区边界无 `0xFFFF` 空槽时的误重置缺陷；`edge_syslog_prepare_queue()` 清空残留队列并归零 `s_log_inflight`/`s_log_drop_cnt`。
- 跃迁: `EMPTY` + `write`/`flush` -> `ACTIVE`；写满回绕 -> `WRAPPED`；`read_reverse` 遇非 `V2` 或序号逆转停止
- 错误码: `ESP_ERR_INVALID_STATE`(未初始化或参数空)、`ESP_ERR_INVALID_ARG`(`fmt` 为空)、`ESP_ERR_NO_MEM`(异步队列满丢弃)、`ESP_ERR_TIMEOUT`(`edge_syslog_flush` 超时)

### 模块: `edge_ota` (双分区 OTA、防降级与防变砖回滚)
- Owner: `components/edge_ota/edge_ota.c`（`s_ota_lock` 临界区保护 `s_ota_state`，独立任务 `edge_ota_task` Core 0 / 8KB 栈）
- States: 升级态 `IDLE`(空闲) `RUNNING`(下载写入目标槽) `REBOOTING`(校验通过准备重启)；镜像态由 Bootloader `otadata` 维护（`NEW` / `PENDING_VERIFY` / `VALID` / `INVALID` / `ABORTED`）
- 并发/防重/取消/幂等: `s_ota_lock` 原子防止并发重入 OTA；当前分区处于 `PENDING_VERIFY` 时 `edge_ota_start_async()` 提前返回 `ESP_ERR_NOT_ALLOWED`；`edge_ota_confirm_valid()` 幂等（非 `PENDING_VERIFY` 直接返回 `ESP_OK`）；默认拦截同版本（`same_version`）与 SemVer 降级（`downgrade_rejected`），`force=true` 可覆盖。
- 恢复: 下载/镜像头/校验失败自动调用 `esp_https_ota_abort()` 并回到 `IDLE`，当前运行分区无损；新固件处于 `PENDING_VERIFY` 时若 Panic/看门狗复位或自检超时，Bootloader/应用自动回滚到上一有效槽位。
- 跃迁: `IDLE` + `edge_ota_start_async` -> `RUNNING`；`RUNNING` + `esp_https_ota_finish==ESP_OK` -> `REBOOTING` -> `esp_restart()`（新分区进入 `PENDING_VERIFY`）；`RUNNING` + 任意错误 -> `esp_https_ota_abort` -> `IDLE`；`PENDING_VERIFY` + `edge_ota_confirm_valid` -> `VALID`；`PENDING_VERIFY` + 崩溃/超时/`edge_ota_rollback_and_reboot` -> 回滚旧槽
- 错误码: `ESP_ERR_INVALID_ARG`(非 `http://`/`https://` URL 或超长)、`ESP_ERR_NOT_ALLOWED`(当前处于 `PENDING_VERIFY`)、`ESP_ERR_INVALID_STATE`(OTA 进行中)、`ESP_ERR_INVALID_VERSION`(同版本或降级被拒)、`ESP_ERR_OTA_ROLLBACK_INVALID_STATE`(无有效回滚分区)、`ESP_ERR_OTA_VALIDATE_FAILED`(镜像校验失败)

### 模块: `modbus_rtu` (RS485 半双工互斥、离线从站退避与在线质量掩码)
- Owner: `components/modbus_rtu/modbus_rtu.c`（`s_bus_mutex` 保护 UART 半双工事务，`MODBUS_BUS_LOCK_TIMEOUT_MS = 1000U`；内部静态平行数组 `s_dev_backoff[]` 维护离线退避，不改动 `modbus_dev_t` 公共 ABI）
- States: `UNINIT`(`s_bus_mutex == NULL`) `SIM_MODE`(`CONFIG_GATEWAY_SIMULATE_SENSOR=y`) `RS485_READY`(硬件 UART 就绪；`CONFIG_GATEWAY_RS485_DE_PIN >= 0` 时启用 `UART_MODE_RS485_HALF_DUPLEX`)；各从站轮询态分 `ONLINE`/`PROBING` 与 `OFFLINE_BACKOFF`(`err_cnt >= 5`, 步长 `2 -> 4 -> 8 -> 16` 周期)
- 并发/防重/取消/幂等: `modbus_read_registers()`（Core 1）与 `modbus_write_single_register()`（Core 0）通过 `s_bus_mutex` 序列化完整「清缓冲 → 发送 → 等待发送完成 → 接收校验」事务，超时 `1000ms` 快速返回避免饿死 TWDT；硬件轮询遇到处于 `OFFLINE_BACKOFF` 的从站时跳过总线读与末尾 `50ms` 帧间延时，避免长期霸占 `s_bus_mutex` 阻塞 `set_relay`。
- 恢复: 读寄存器先收 3 字节帧头，遇 `func | 0x80` 异常响应仅补读 2 字节 CRC 即返回 `ESP_ERR_INVALID_RESPONSE` 并释放互斥锁；离线从站到期探测成功立即清零 `err_cnt` 与退避状态恢复正常轮询；`modbus_rtu_init()` 重置从站在线态、错误计数与退避状态。
- 跃迁: `RS485_READY` + `read/write` -> 持锁事务 -> 正常/异常/超时/CRC错均经 `unlock` 释放 `s_bus_mutex`；`ONLINE` + 连续失败 5 次 -> `OFFLINE_BACKOFF`；`OFFLINE_BACKOFF` + 到期探测成功 -> `ONLINE`
- 错误码: `ESP_ERR_INVALID_ARG`(空指针或寄存器数越界)、`ESP_ERR_TIMEOUT`(获取互斥锁或 UART 读取超时)、`ESP_ERR_INVALID_RESPONSE`(从站异常帧 `func|0x80` 或帧头不匹配)、`ESP_ERR_INVALID_CRC`(CRC16 校验失败)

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
