# 项目状态机与契约库 (STATES.md) v4.6

> Step 1 只读下方索引，命中模块再读对应登记块。只记录本项目真实存在的状态机、生命周期、错误码、跨模块契约。复杂模式参考 `examples/STATES_EXAMPLE.md`（范例，非本项目契约）。
> 状态/错误码增删改名或语义变化时，本文件登记块与索引**与代码同一批修改**（CORE Step 4.2），否则交付阻断。
> 契约的正确性由“守护测试 / 验证方式”证明，本文件不单独标注 PASS；新增契约须同时指明守护测试，没有自动化测试则明确标“无自动化（需手工验收）”。

## 索引

| 模块 | 状态所有者 | 守护测试 / 验证方式 | 最近变更 |
|---|---|---|---|
| `net_mqtt` (QoS0/QoS1 异步入队、16 槽 PUBACK 环形匹配、上行闸门、`tx_id` 切换握手、SNTP、MQTTS 与可选账密认证) | `components/net_mqtt/net_mqtt.c` | `tests/test_c_host_suite.py` + `idf.py build` + Wokwi/MQTTX 手工验收 | v1.5-m2-mqtt-auth / 2026-12-24 |
| `cmd_auth` (下行指令 HMAC-SHA256、全树重复键拒绝与未对时 `boot_id` 防重放鉴权) | `main/cmd_auth.c` | `tests/test_c_host_suite.py` + `tests/test_cmd_auth.py` + 四配置 `idf.py build` | v1.5-m2-cmd-auth / 2026-12-24 |
| `app_main` (双通道遥测含可选 `epoch`、认证解耦双入口 `cmd_task`、`"gw_net"` v2 无条件覆盖加载、Coredump 摘要与 BLE/UI 编排) | `main/app_main.c` | `tests/test_dual_channel_payload.py` + `tests/test_cmd_auth.py` + `tests/test_partition_layout.py` + 四配置 `idf.py build` | v1.5-m3-coredump-epoch / 2026-12-24 |
| `gateway_ui` (ILI9341 LVGL 双页展示、`ui_ctrl` TWDT、顶栏 BLE/配网双角标、PAGE 3s 长按与 Passkey 覆盖层) | `components/gateway_ui/gateway_ui.c` | `idf.py build` + Wokwi ILI9341/四键手工验收 | v1.5-m3-ui-twdt-badge / 2026-12-24 |
| `modbus_rtu` (RS485 半双工互斥、离线退避上电继电器同步、`0x06` 异常快返与 `10ms` 帧间隔) | `components/modbus_rtu/modbus_rtu.c` | `tests/test_modbus_protocol.py` + `tests/test_c_host_suite.py` + `idf.py build` | v1.5-m3-modbus-sync / 2026-12-24 |
| `edge_config` (NVS `"gw_cfg"` 业务参数、`"gw_net"` 原子网络 Blob v2/v1 兼容与 `boot_id` 持久化) | `components/edge_storage/edge_config.c` | `tests/test_c_host_suite.py` + `idf.py build` | v1.5-m2-netcfg-v2 / 2026-12-24 |
| `edge_cache` (NOR Flash 紧凑缓存 v3、独立锁与无锁原子统计) | `components/edge_storage/edge_storage.c` | `tests/test_c_host_suite.py` | v1.5-m1-storage-wrap / 2026-12-24 |
| `edge_syslog` (NOR Flash 异步环形日志 v2、独立锁与原子在途刷盘) | `components/edge_storage/edge_syslog.c` | `tests/test_c_host_suite.py` + `idf.py build` | v1.5-m1-storage-wrap / 2026-12-24 |
| `edge_ota` (双分区 OTA、防降级与防变砖回滚) | `components/edge_ota/edge_ota.c` | `tests/test_cmd_auth.py` + 双配置 `idf.py build` + Wokwi/MQTT 手工验收 | m5-auth-tls-ota / 2026-11-30 |
| `ble_gateway` (NimBLE LE SC-Only 安全传输、双 GATT 服务、Core 0 `ble_tx` 序号精确 `NOTIFY_TX` 与禁用桩) | `components/ble_gateway/ble_gateway.c` | `tests/test_c_host_suite.py` (`ble_prov_core`) + 四配置 `idf.py build` + 真机手工验收 | v1.5-m2-ble-seq / 2026-12-24 |
| `prov_txn` (纯 C11 两阶段配网事务状态机、`tx_id`、MQTT 凭据安全合并与错误码表) | `main/prov_txn.c` | `tests/test_c_host_suite.py` + 四配置 `idf.py build` | v1.5-m2-mqtt-auth / 2026-12-24 |
| `prov_worker` (Core 0 配网事务编排、上行闸门、`sim_offline` 先回滚再快退与物理窗投递) | `main/prov_worker.c` | `tests/test_c_host_suite.py` + 四配置 `idf.py build` + 真机手工验收 | v1.5-m2-prov-race / 2026-12-24 |

## 登记块

### 模块: `net_mqtt` (QoS0/QoS1 异步入队、16 槽 PUBACK 环形匹配、上行闸门、`tx_id` 切换握手、SNTP、MQTTS 与可选账密认证)
- Owner: `components/net_mqtt/net_mqtt.c`（单例 `s_mqtt_client` + `s_net_cfg_mutex` + `s_wifi_disc_sem` + `s_pub_mutex` + `s_puback_sem` + `s_puback_lock`/`s_diag_lock` + 16 槽 `s_puback_ring` + `_Atomic` `s_uplink_gate_open`/`s_switching`/`s_tx_id` + `s_broker_ack_seen` + `esp_netif_sntp`）
- States: `IDLE`(未发布/无 in-flight `s_pending_msg_id == -1`) `IN_FLIGHT`(等待匹配 `msg_id` 的 `MQTT_EVENT_PUBLISHED`) `ABORTED`(断连/错误/模拟断网/关闸门提前唤醒)；切换态 `SWITCHING`(`s_switching==true` 抑制自动重连并等待主动断开消费)；上行闸门态 `GATE_OPEN`/`GATE_CLOSED`；另维护原始链路诊断 `net_mqtt_link_diag_t`（`tx_id`、`wifi_associated`、`got_ip`、`mqtt_connected`、`suback_received`、`last_wifi_reason`、`last_err`）、SNTP 对时状态（`net_mqtt_is_time_synced()`）与 Broker 交互确认标记（`net_mqtt_has_broker_ack()`）。
- 核心不变量: `net_mqtt_is_connected()` 与 `net_mqtt_has_broker_ack()` 在 `s_sim_offline` 或上行闸门关闭时恒返回 `false`；Wi-Fi 凭据恒用 `WIFI_STORAGE_RAM` 不写 `nvs.net80211`；MQTT 密码明文严禁出现在任何日志。
- 并发/防重/取消/幂等: `net_mqtt_start_ex()`/`net_mqtt_reconfigure_ex()`（兼容包装 `net_mqtt_start()`/`net_mqtt_reconfigure()`）支持可选私有 Broker `username`/`password`（`s_mqtt_username`/`s_mqtt_password`，在 `s_net_cfg_mutex` 保护下快照传入 `esp_mqtt_client_init()` 并用毕清零临时缓冲）；`net_mqtt_publish_qos0()`/`net_mqtt_publish()` 持 `s_net_cfg_mutex` 非阻塞入队（绕开 `s_pub_mutex`）并与 `net_mqtt_reconfigure_ex()` 句柄销毁安全隔离；`net_mqtt_publish_qos1_sync()` 由 `s_pub_mutex` 序列化，16 槽 `s_puback_ring` 防并发/迟到 PUBACK 覆写；`net_mqtt_set_uplink_gate(false)` 关闭期间中止在途 PUBACK 并丢弃 `MQTT_EVENT_DATA` 下行指令，SUBSCRIBE/SUBACK 照常执行；`net_mqtt_reconfigure_ex()` 按「置 `s_switching` → 任务上下文 `stop+destroy` 旧客户端 → `esp_wifi_disconnect()` 分片等待且喂 TWDT → `s_net_cfg_mutex` 更新快照/账密与 `s_tx_id` → 清 `s_switching` 重连，忽略 `handler_args != s_tx_id` 旧事件」执行。
- 恢复: `MQTT_EVENT_DISCONNECTED` / `MQTT_EVENT_ERROR` / `WIFI_EVENT_STA_DISCONNECTED` / `net_mqtt_set_sim_offline(true)` / `net_mqtt_set_uplink_gate(false)` 立即调用 `abort_pending_puback()`；Wi-Fi 断连 reason（`2/15/202/204` → `WIFI_AUTH_FAILED`、`201/210/211/212` → `WIFI_NO_AP_FOUND`）与 `esp_mqtt_error_codes_t`（DNS/TLS/AUTH/CONNECT_TIMEOUT）实时映射至 `net_mqtt_link_err_t`；重连进入 `MQTT_EVENT_CONNECTED` 时自动 QoS1 续订 `s_cmd_topic`。
- 跃迁: `IDLE` + `publish_qos1_sync` -> `IN_FLIGHT`；`IN_FLIGHT` + `MQTT_EVENT_PUBLISHED(msg_id匹配)` -> `IDLE`(`ESP_OK`)；`IN_FLIGHT` + `DISCONNECTED/SIM_OFFLINE/GATE_CLOSED` -> `IDLE`(`ESP_ERR_INVALID_STATE`)；`IN_FLIGHT` + `ERROR` -> `IDLE`(`ESP_FAIL`)；`IN_FLIGHT` + 超时 -> `IDLE`(`ESP_ERR_TIMEOUT`)；`NORMAL` + `net_mqtt_reconfigure(tx_id)` -> `SWITCHING` -> `NORMAL(tx_id)`
- 错误码: `ESP_ERR_INVALID_ARG`: 空指针/空 SSID 或 URI/`timeout_ms==0`；`ESP_ERR_INVALID_STATE`: 未初始化/未联网/模拟断网/上行闸门关闭/等待期间断连；`ESP_ERR_TIMEOUT`: 获取锁或等待 PUBACK 超时；`ESP_FAIL`: 入队失败或 MQTT 错误；链路诊断枚举 `net_mqtt_link_err_t`（`WIFI_AUTH_FAILED`、`WIFI_NO_AP_FOUND`、`WIFI_CONNECT_TIMEOUT`、`DHCP_TIMEOUT`、`MQTT_DNS_FAILED`、`MQTT_CONNECT_TIMEOUT`、`MQTT_TLS_FAILED`、`MQTT_AUTH_FAILED`）

### 模块: `cmd_auth` (下行指令 HMAC-SHA256、全树重复键拒绝与未对时 `boot_id` 防重放鉴权)
- Owner: `main/cmd_auth.c`（只读 NVS `"gw_sec"/"cmd_hmac_key"` 密钥缓存 + 16 槽位 `nonce` 环形防重放表）
- States: `DEV_BYPASS`(`CONFIG_GATEWAY_CMD_AUTH_REQUIRED=n` 且无 `sig` 字段放行；有 `sig` 仍强制校验) `STRICT_ENFORCED`(`CONFIG_GATEWAY_CMD_AUTH_REQUIRED=y` 全量验签)
- 核心不变量: 重复 JSON 键在入口即拒绝（早于 `DEV_BYPASS`）；仅在 HMAC-SHA256 验签成功后才写入 `nonce` 防重放环；SNTP 未对时时签名包必须绑定当前 `edge_storage_get_boot_id()`。
- 并发/防重/取消/幂等: 仅在 Core 0 独立高优先级 `cmd_task` 单线程消费 `s_cmd_queue` 时调用；`cmd_auth_verify()` 最入口（早于 `DEV_BYPASS` 与 `"sig"` 提取）递归拒绝整棵 JSON 树的重复键（返 `"invalid_json"`）；按排序键规范化 JSON（排除 `sig`）计算 `mbedtls_md_hmac(SHA256)` 并常量时间比对；仅在验签通过后写入 `nonce` 防重放环，防止伪造包污染缓存；日志禁止输出密钥或摘要原文。
- 恢复: SNTP 未对时时采用单调运行时间窗并强制签名绑定持久化 `boot_id`（缺失或不等返 `"auth_boot_mismatch"`，防跨重启重放），SNTP 已对时向后兼容（若携带可选 `"boot"` 则须匹配）；密钥缺失不崩溃，仅在需验签时拒绝并返回 `"auth_key_missing"`。
- 跃迁: 收到指令 JSON -> 入口全树重复键检查 -> 校验密钥/必填字段 -> 校验 `boot_id` 与时间窗 -> 校验 `nonce` 重放 -> 校验 HMAC-SHA256 -> 记录 `nonce` 放行或返回错误码
- 错误码: `invalid_json`(非对象或含重复键)、`auth_key_missing`(NVS 未灌装密钥)、`auth_missing`(缺少 `ts`/`nonce`/`sig`)、`auth_boot_mismatch`(未对时缺失/不匹配或已对时可选 `boot` 不匹配)、`auth_expired`(超出时间窗)、`auth_replay`(`nonce` 重放)、`auth_invalid_sig`(签名格式或 HMAC 校验失败)

### 模块: `app_main` (双通道遥测含可选 `epoch`、认证解耦双入口 `cmd_task`、`"gw_net"` v2 无条件覆盖加载、Coredump 摘要与 BLE/UI 编排)
- Owner: `main/app_main.c` + `main/cmd_handler.c` + `main/telemetry_service.c`（`s_live_queue` 深度 1 覆写、`s_history_queue` 深度 64 FIFO、`s_cmd_queue` 深度 16 / `cmd_message_t` 513B；Core 0 独立高优先级 `cmd_task` prio 5 / 6144B + `mqtt_live_task` prio 4 + `mqtt_upload_task` prio 4；启动优先 `edge_net_config_load()` 加载 `"gw_net"`，只要 `has_mqtt && uri[0]!='\0'` 即**无条件采用其 `username`/`password`（含空串 `""`）覆盖 Kconfig 默认值**防回退泄漏；启动期堆分配 `esp_core_dump_summary_t` 提取 `coredump` 摘要并在异常复位时写 `syslog`）
- States: 控制面入口分 `CMD_SRC_MQTT`（走 `cmd_auth_verify()`）与 `CMD_SRC_BLE`（跳过 HMAC，走 LE SC 会话 + 命令白名单），`source` 仅由入口函数写入、严禁从 JSON 解析；在线实时流与无积压直发历史流使用 `160B` 缓冲在 SNTP 已对时时附带可选 `"epoch"`（Flash 离线缓存路径保持原格式）；`mqtt_upload_task` 在 `200ms` 循环检测 BLE/配网状态跃迁并推送 UI 快照与非阻塞 `ble_gateway_update_status()`；`ota_self_test_tick()` 不受 BLE 连接状态阻塞。
- 核心不变量: `msg->source` 永不从 JSON 解析；`"gw_net"` 有效 MQTT 配置无条件覆盖 Kconfig 账密；配网非 `IDLE` 时同时拦截 MQTT `ota`/`rollback` 与 BLE `net_reset`（均返 `prov_in_progress`）。
- 并发/防重/取消/幂等: `cmd_handler_on_ble_cmd()` 非阻塞入队，队满返 `ESP_ERR_NO_MEM`（供 GATT 返 `BLE_ATT_ERR_INSUFFICIENT_RES`）；BLE 回执严禁 `cmd_task` 直调 NimBLE API，经回调投递 `ble_gateway_send_ops_ack()`（短回执 `Ops Ack` + 长结果如 `get_status` 置 `more:true` 写 `Ops Result` `<=1KB`，不含密码）；BLE `reboot` 等待 `ble_gateway_wait_notify_tx()` 或超时后再重启；配网非 `IDLE` 时拒绝 MQTT `ota`/`rollback` 与 BLE `net_reset`（均返 `prov_in_progress`）；`get_status` 向后兼容新增 `internal_free_heap`/`internal_min_free_heap`/`internal_largest_block`/`internal_dma_free_heap`/`psram_free_heap`/`ble_*`/`prov_state`、`coredump_valid`/`last_crash`（`task`/`pc`/`cause`）与 `stack_hwm.{prov_worker,ble_tx}`；MQTT 新增 `ble_adv` 开关 `REMOTE` 窗。
- 恢复: 非法 JSON / 鉴权失败 / 越权指令 / 未知 `cmd` / 参数越界不崩溃，按来源回传 `{"ok":false,"err":"..."}` 并写脱敏 `syslog`；`ble_gateway_init()` 因内存不足跳过时系统正常无蓝牙运行；`reboot`/`rollback` 先等 PUBACK/`NOTIFY_TX` 再刷盘重启。
- 跃迁: `MQTT_EVENT_DATA`/`BLE Ops Write` -> `s_cmd_queue(source)` -> `cmd_task` -> 入口鉴权/白名单 -> `handle_single_command` -> MQTT `cmd_ack` 或 BLE `Ops Ack/Result`
- 错误码: 新增 `ble_cmd_forbidden`、`PHYSICAL_WINDOW_REQUIRED`、`prov_in_progress`、`ble_disabled`、`invalid_ble_adv_param`，其余保持向后兼容

### 模块: `prov_worker` (Core 0 配网事务编排、上行闸门、`sim_offline` 先回滚再快退、`force_save`/`net_reset` 与物理窗投递)
- Owner: `main/prov_worker.c`（Core 0 `prov_worker_task` prio 4 / 5120B、有界队列 `s_prov_queue` 深度 4、独占持有 `prov_txn_t` 与 `s_active_cfg`、`_Atomic` `s_atomic_state`；仅在 `ble_gateway_is_enabled()==true` 时启动任务，默认 Wokwi 配置零额外栈开销）
- States: 同步映射 `prov_txn` 八态（`IDLE` / `VALIDATING` / `TRIAL_CONNECTING` / `MQTT_VERIFIED` / `COMMIT` / `FORCE_COMMIT` / `ROLLBACK` / `RECOVERING`）
- 核心不变量: 试连期间上行闸门恒关闭，且在任何退出路径（含 `sim_offline` 快退）恢复打开上行闸门前，RAM Wi-Fi/MQTT 配置必须已提交为验证通过的 `target_cfg` 或回滚还原为 `old_cfg`。
- 并发/防重/取消/幂等: 接收三类非阻塞事件（`PROV_EV_SUBMIT`、`PROV_EV_OPEN_PHYSICAL_WINDOW`、`PROV_EV_NET_RESET`），队满返 `ESP_ERR_NO_MEM`；试连前调用 `net_mqtt_set_uplink_gate(false)` 防止未验证 Broker 误消费/删除离线缓存；轮询 `net_mqtt_get_link_diag()` 按 `200ms` 分片喂 TWDT 20s；核心状态只读查询（`prov_worker_is_active()`/`prov_worker_get_state_str()`）完全无锁；临时凭据快照用毕立即清零。
- 恢复: 试连命中链路错误/超时或 NVS 写入失败自动执行 `ROLLBACK -> RECOVERING` 调用 `net_mqtt_reconfigure_ex()` 恢复 `old_cfg` 快照；试连期检测到 `net_mqtt_is_sim_offline()` 时置 `PROV_ERR_SIM_OFFLINE` 先转 `ROLLBACK -> RECOVERING` 还原 RAM `old_cfg` 再在恢复循环首拍立即以 `recovered=false` 快退并重开上行闸门（防恢复联网后直连未验证新 Broker）；`net_reset` 擦除 `"gw_net"` 并通过 `net_mqtt_reconfigure_ex()` 切回编译默认配置（含默认 MQTT 账密）。
- 跃迁: `IDLE` + `PROV_EV_SUBMIT` -> 试连/直写 -> `APPLIED`/`SAVED_UNVERIFIED` 或 `ROLLBACK -> RECOVERING -> FAILED`；`PROV_EV_OPEN_PHYSICAL_WINDOW` -> `ble_gateway_open_window(PHYSICAL, 0)`；`PROV_EV_NET_RESET` -> `edge_net_config_reset()` + `net_mqtt_reconfigure(defaults)`
- 错误码: `ESP_ERR_NO_MEM`(队列满)、`ESP_ERR_INVALID_STATE`(未启用/未启动)、`ESP_ERR_INVALID_ARG`；事务错误码完整复用 `prov_txn`（§2.3.4）

### 模块: `gateway_ui` (ILI9341 LVGL 双页展示、`ui_ctrl` TWDT、顶栏 BLE/配网双角标、PAGE 释放短按/长按 3s 维护回调、Passkey 覆盖层与 10s 息屏)
- Owner: `components/gateway_ui/gateway_ui.c`（板级驱动 `ui_bsp.c`、主监控页与 `lv_layer_top()` Passkey 覆盖层 `ui_screen_main.c`、Syslog 页 `ui_screen_syslog.c`；Core 1 `esp_lvgl_port` 任务 + 接入 TWDT 的 `ui_ctrl_task` + `s_state_mutex` + 脏检查渲染缓存；通过 `gateway_ui_state_t`（含 `ble_window`/`ble_connected`/`prov_active`）、`gateway_ui_toggle_sim_offline_cb_t` 与 `gateway_ui_maint_window_cb_t` 与网络/BLE 层完全解耦）
- States: `AWAKE_MAIN`(主监控页，顶栏左标题 `"ESP32-S3"` + 右侧并排网络主角标与 BLE/配网副角标 `PROV...`/`BLE PHY`/`BLE REM`/`BLE ON`，空闲隐藏) `AWAKE_SYSLOG`(Syslog 倒序分页) `SLEEP`(10s 无操作黑屏+关背光/显示)；独立覆盖层态 `PASSKEY_HIDDEN` / `PASSKEY_VISIBLE`(显示 6 位一次性 Passkey，显示期间暂缓自动息屏)
- 核心不变量: 严守 `lvgl_port_lock -> s_state_mutex` 单向锁序且零 Flash 锁嵌套；`ui_ctrl_task` 每 `<= 500ms` 喂 TWDT（`100ms` 节拍，`500ms` 周期脏刷新，BLE/配网快照由 `mqtt_upload_task` 在 `200ms` 循环跃迁推送）。
- 并发/防重/取消/幂等: 4 颗物理按键（`NET=4, PAGE=5, UP=6, DN=7`）不改 `diagram.json` 引脚映射；NET/UP/DOWN 维持 `GPIO_INTR_NEGEDGE`，PAGE 键改为 `GPIO_INTR_ANYEDGE` 发独立位 `BTN_BIT_PAGE_EDGE`（保留 `BTN_BIT_PAGE` 给触摸按钮），`ui_ctrl` 在 100ms 节拍检测电平：按住 `<3s` 松开执行短按翻页/唤醒，按住满 `3s` 立即唤醒并锁外非阻塞触发一次 `s_maint_window_cb()`（松开不再翻页）；`gateway_ui_update_state()` 在 `ble_window`/`ble_connected`/`prov_active`/`sim_offline`/`mqtt_connected` 发生跃迁时发 `BTN_BIT_STATE_UPDATE` 立即唤醒 `ui_ctrl` 刷新屏幕（`<250ms`）；`gateway_ui_show_passkey()`/`clear_passkey()` 仅持 `s_state_mutex` 写入状态并 `xTaskNotify(BTN_BIT_PASSKEY_UPDATE)`，由 Core 1 `ui_ctrl` 统一执行唤醒与 `lvgl_port_lock -> ui_screen_main_set_passkey_locked()`，严格守住 `lvgl_port_lock -> s_state_mutex` 锁顺序与零 Flash 锁嵌套；Syslog 页继续采用两阶段刷新；`gateway_ui_wake()` 幂等。
- 恢复: 开启 `CONFIG_GATEWAY_LCD_DOUBLE_BUFFER` 时先检查内部 DMA RAM 最大连续空闲块，不足则告警并自动降级为单缓冲；息屏后任意按键、`gateway_ui_wake()` 或 `gateway_ui_show_passkey()` 立即点亮显示与背光并恢复原页面；超过 `CONFIG_GATEWAY_SCREEN_SLEEP_SEC` 无操作且未显示 Passkey 时自动息屏。
- 跃迁: `AWAKE_MAIN`/`AWAKE_SYSLOG` + 空闲超时 `10s` -> `SLEEP`；`SLEEP` + 任意按键/唤醒/`show_passkey` -> 原页唤醒；`AWAKE_MAIN` <-> `AWAKE_SYSLOG`(PAGE 短按释放或触摸)；PAGE 长按 `3s` -> 唤醒 + `s_maint_window_cb()`（不翻页）；`PASSKEY_HIDDEN` <-> `PASSKEY_VISIBLE`(`show_passkey`/`clear_passkey`)
- 错误码: `ESP_ERR_NO_MEM`(`s_state_mutex` 创建失败)；`ESP_FAIL`(`lvgl_port_add_disp` 失败)；`ESP_ERR_INVALID_STATE`(面板未初始化调用 `ui_bsp_panel_disp_on_off`)

### 模块: `edge_config` (NVS `"gw_cfg"` 业务参数、`"gw_net"` 原子网络 Blob v2/v1 兼容与 `boot_id` 持久化)
- Owner: `components/edge_storage/edge_config.c`（业务配置命名空间 `"gw_cfg"` 与独立网络凭据命名空间 `"gw_net"` 单键 `"net_cfg"` 均受独立 `s_cfg_mutex` 保护，与 `s_cache_mutex`/`s_syslog_mutex` 完全解耦；启动计数命名空间 `"gw_sys"` 由 `edge_storage.c` 存 `boot_id`）
- States: 业务配置 `DEFAULTS`(首次启动/已执行 `factory_reset`) / `PERSISTED`(已写入 NVS 并 `nvs_commit`)；网络配置 `NET_ABSENT`(无 `"gw_net"` 或损坏回退编译默认) / `NET_PERSISTED`(有效 `magic=0x47574E43`/`version=2`/`crc32` 436B 含可选 MQTT 账密零隐式填充原子 Blob，无损兼容加载历史 `v1` 308B)
- 核心不变量: `edge_config_save()` 与 `edge_net_config_save()` 仅在值/规范化字节实际变化时调用 `nvs_commit()`；`factory_reset` 永不擦除 `"gw_net"`、`"gw_sys"` 与 `"gw_sec"`；日志严禁输出 `wifi_pass` 与 `mqtt.password`。
- 并发/防重/取消/幂等: `edge_storage_init()` 幂等初始化 NVS 并将 `"gw_sys"/"boot_id"` 单调加 1；`edge_config_save()` 与 `edge_net_config_save()` 均在值/规范化 Blob 字节发生变化时才写入并 `nvs_commit()`，降低 Flash 磨损；`edge_net_config_save()` 构造前整体 `memset(0)` 确保确定性 CRC 与字节比较；日志严禁输出 `wifi_pass` 明文。
- 恢复: `ESP_ERR_NVS_NO_FREE_PAGES`/`ESP_ERR_NVS_NEW_VERSION_FOUND` 自动擦除重建；`"gw_cfg"` 缺失或非法范围回退默认值（`1000ms`、`relay=0`）；`"gw_net"` 缺失、长度不符、`magic`/`version`/`crc32` 校验失败或字符串未 NUL 终止时返回 `ESP_ERR_NOT_FOUND` 并清零输出，调用方回退编译默认值；`edge_config_reset()`（`factory_reset`）仅擦除 `"gw_cfg"`，保留 `"gw_net"`、`"gw_sys"/"boot_id"` 与 `"gw_sec"`；`edge_net_config_reset()` 仅擦除 `"gw_net"`（已空时跳过提交）且不影响 `"gw_cfg"`。
- 跃迁: `DEFAULTS` + `edge_config_save` -> `PERSISTED`；`PERSISTED` + `edge_config_reset` -> `DEFAULTS`；`NET_ABSENT` + `edge_net_config_save` -> `NET_PERSISTED`；`NET_PERSISTED` + `edge_net_config_reset` -> `NET_ABSENT`
- 错误码: `ESP_ERR_INVALID_ARG`(参数越界或空指针)、`ESP_ERR_INVALID_STATE`(未初始化)、`ESP_ERR_NOT_FOUND`(`edge_net_config_load` 无有效配置或损坏回退)、底层 NVS 错误码；写失败时 `app_main` 返回 `cmd_ack` `err:"nvs_save_failed"` 并写 `GW_LOG_ERROR`

### 模块: `edge_cache` (NOR Flash 紧凑缓存 v3、独立锁与无锁原子统计)
- Owner: `components/edge_storage/edge_storage.c`（自定义 `cache` 分区，v3 为 `32B` 定长槽位 / `128` 槽每扇区，v2 为 `128B` 定长槽位，独立 `s_cache_mutex` 保护，与 `s_syslog_mutex` 严禁嵌套）
- States: `EMPTY`(`pending==0`) `ACTIVE`(`0 < pending < max_slots`) `FULL`(`pending == max_slots`)；运行模式分 `V2_COMPAT`（存在未排空 v2 或外部注入的 `PENDING_VERIFY`）与 `V3_COMPACT`（`edge_cache_is_v3_active()==true`）
- 核心不变量: 所有 Flash 原地覆写严守 NOR `1 -> 0` 位清零；判空唯一依据 `s_cache_pending_cnt == 0`；仅收到 Broker `PUBACK` 后调用 `edge_cache_ack()`/`edge_cache_ack_n()`；`s_cache_mutex` 与 `s_syslog_mutex` 严禁嵌套。
- 并发/防重/取消/幂等: 写/读/确认接口受独立 `s_cache_mutex` 保护；`s_cache_pending_cnt`、`s_cache_total_pushed`、`s_cache_total_drained`、`s_cache_corrupt_cnt`、`s_cache_v3_active` 均采用 C11 `_Atomic`，所有只读统计与模式查询完全无锁；由调用方通过 `edge_storage_set_ota_pending_verify(bool)` 注入 OTA 待验证态（默认 `false`，不反向依赖 `app_update`）；v2/v3 均采用两阶段原子提交（先写体部再写 `0x5A5AA5A6`/`0x5A5AA5B6`），逻辑删除与坏槽位作废均按当前格式写入对应 `SENT` 魔数（v2 `0x5A5AA500` / v3 `0x5A5AA5B0`，遵守 NOR 1→0 位清零），`edge_cache_ack_n()` 通过 `edge_cache_is_magic_sent()` 跳过双版本已删除槽位绝不重复扣减 `pending_cnt`；`edge_cache_peek_batch()` + `edge_cache_ack_n()` 支持批量 FIFO 读取与确认；判空以 `s_cache_pending_cnt == 0` 为唯一判据。
- 恢复: `scan_cache_partition()` 采用扇区头索引扫描 + 32 位 `[1, 0xFFFFFFFE]` 模半环比较 `edge_seq_is_newer()`：Pass 1 仅对 `VALID` 首槽校验 CRC32（坏 CRC 保留 `sec_seq` 并标 `sec_force_fine` 不丢扇区，`SENT` 首槽不验 CRC）；Pass 2 对中间 `VALID` 头扇区探测末槽，仅在 `!sec_force_fine` 且首末槽均有效且模差匹配满扇区槽数时按 O(1) 满算，否则细扫精确恢复 `valid_cnt` 与 `min_valid_off`（细扫遇 `pos>0` 坏 `VALID` 槽当场作废为 `SENT`，遇 `pos==0` 坏 `VALID` 槽仅记入 `s_boot_corrupt_head_bitmap` 保持单 `SENT` 头不变量且防运行时重复扣减 `pending_cnt`）；运行时 `peek`/`peek_batch`/`ack_n` 跳过空/未提交 `0xFFFFFFFF` 槽绝不扣减 `pending_cnt`，`peek_batch` 在 `collected>0` 时绝不提前作废后续扇区首槽（`off % 4096 == 0`）防 `PUBACK` 前出现双 `SENT` 头扇区；v2 排空且固件非 `PENDING_VERIFY` 后在下一扇区边界自动切至 v3。
- 跃迁: `EMPTY` + `push_record` -> `ACTIVE`；`ACTIVE` + 写满 -> `FULL`；`V2_COMPAT` + `pending==0 && !PENDING_VERIFY` -> `V3_COMPACT`
- 错误码: `ESP_ERR_NOT_FOUND`(队空)、`ESP_ERR_NOT_SUPPORTED`(`V2_COMPAT` 下调用 `peek_batch`)、`ESP_ERR_INVALID_CRC`(载荷 CRC 损坏并持久化作废)、`ESP_ERR_INVALID_STATE`(记录头非法)、`ESP_ERR_INVALID_SIZE`(调用方缓冲不足)、`ESP_ERR_INVALID_ARG`(空指针/超长)

### 模块: `edge_syslog` (NOR Flash 异步环形日志 v2、独立锁与原子在途刷盘)
- Owner: `components/edge_storage/edge_syslog.c`（自定义 `syslog` 分区，`64B` 定长槽位，`SYSLOG_MAGIC_V2=0xA55B` + 单调 `seq_id` + 截断 `boot_id_lo`；有界队列 `s_log_queue` 深度 `32` + Core 0 低优先级 `syslog_writer_task` 后台任务 + 独立 `s_syslog_mutex`，与 `s_cache_mutex` 严禁嵌套）
- States: `EMPTY`(`cnt==0`) `ACTIVE`(`!wrapped`) `WRAPPED`(`s_log_wrapped==true`)
- 核心不变量: `edge_syslog_write()` 永不阻塞调用方；`s_log_inflight` 在入队前原子 `+1`、落盘或入队失败后 `-1` 防刷盘竞态；`s_syslog_mutex` 与 `s_cache_mutex` 严禁嵌套。
- 并发/防重/取消/幂等: `s_log_valid_cnt`、`s_log_drop_cnt`、`s_log_inflight` 采用 C11 `_Atomic`，`edge_syslog_count()`/`edge_syslog_drop_count()` 完全无锁；`edge_syslog_write()` 先 `atomic_fetch_add(&s_log_inflight, 1)` 再非阻塞入队，队满立即 `atomic_fetch_sub(1)` 回滚并返回 `ESP_ERR_NO_MEM`；`syslog_wr` 每批最多写 8 条（每条写完立即 `atomic_fetch_sub(&s_log_inflight, 1)`）后释放 `s_syslog_mutex` 并喂 TWDT（`<=500ms`）；受控重启/回滚前调用 `edge_syslog_flush(timeout_ms)` 等待 `s_log_inflight == 0`（消除判空空窗）；旧版 `0xA55A` 条目冷启动安全忽略并在后续擦写回收。
- 恢复: `scan_syslog_partition()` 与 `edge_syslog_read_reverse()` 统一采用 32 位 `[1, 0xFFFFFFFE]` 模半环比较 `edge_seq_is_newer()` 定位 `s_log_write_off`、`s_log_wrapped` 与跨回绕倒序读取（整槽位非全 `0xFF` 脏槽对齐至下一扇区），消除满环停在扇区边界无 `0xFFFF` 空槽时的误重置缺陷与回绕截断；`edge_syslog_prepare_queue()` 清空残留队列并归零 `s_log_inflight`/`s_log_drop_cnt`。
- 跃迁: `EMPTY` + `write`/`flush` -> `ACTIVE`；写满回绕 -> `WRAPPED`；`read_reverse` 遇非 `V2` 或序号逆转停止
- 错误码: `ESP_ERR_INVALID_STATE`(未初始化或参数空)、`ESP_ERR_INVALID_ARG`(`fmt` 为空)、`ESP_ERR_NO_MEM`(异步队列满丢弃)、`ESP_ERR_TIMEOUT`(`edge_syslog_flush` 超时)

### 模块: `edge_ota` (双分区 OTA、防降级与防变砖回滚)
- Owner: `components/edge_ota/edge_ota.c`（`s_ota_lock` 临界区保护 `s_ota_state`，独立任务 `edge_ota_task` Core 0 / 8KB 栈）
- States: 升级态 `IDLE`(空闲) `RUNNING`(下载写入目标槽) `REBOOTING`(校验通过准备重启)；镜像态由 Bootloader `otadata` 维护（`NEW` / `PENDING_VERIFY` / `VALID` / `INVALID` / `ABORTED`）
- 核心不变量: `PENDING_VERIFY` 态禁止启动新 OTA；仅在核心任务心跳 + Wi-Fi/MQTT + Broker ACK 全部就绪后才调用 `edge_ota_confirm_valid()`；失败回滚不破坏另一有效槽。
- 并发/防重/取消/幂等: `s_ota_lock` 原子防止并发重入 OTA；当前分区处于 `PENDING_VERIFY` 时 `edge_ota_start_async()` 提前返回 `ESP_ERR_NOT_ALLOWED`；`edge_ota_confirm_valid()` 幂等（非 `PENDING_VERIFY` 直接返回 `ESP_OK`）；默认拦截同版本（`same_version`）与 SemVer 降级（`downgrade_rejected`），`force=true` 可覆盖。
- 恢复: 下载/镜像头/校验失败自动调用 `esp_https_ota_abort()` 并回到 `IDLE`，当前运行分区无损；新固件处于 `PENDING_VERIFY` 时若 Panic/看门狗复位或自检超时，Bootloader/应用自动回滚到上一有效槽位。
- 跃迁: `IDLE` + `edge_ota_start_async` -> `RUNNING`；`RUNNING` + `esp_https_ota_finish==ESP_OK` -> `REBOOTING` -> `esp_restart()`（新分区进入 `PENDING_VERIFY`）；`RUNNING` + 任意错误 -> `esp_https_ota_abort` -> `IDLE`；`PENDING_VERIFY` + `edge_ota_confirm_valid` -> `VALID`；`PENDING_VERIFY` + 崩溃/超时/`edge_ota_rollback_and_reboot` -> 回滚旧槽
- 错误码: `ESP_ERR_INVALID_ARG`(非 `http://`/`https://` URL 或超长)、`ESP_ERR_NOT_ALLOWED`(当前处于 `PENDING_VERIFY`)、`ESP_ERR_INVALID_STATE`(OTA 进行中)、`ESP_ERR_INVALID_VERSION`(同版本或降级被拒)、`ESP_ERR_OTA_ROLLBACK_INVALID_STATE`(无有效回滚分区)、`ESP_ERR_OTA_VALIDATE_FAILED`(镜像校验失败)

### 模块: `modbus_rtu` (RS485 半双工互斥、离线退避上电继电器同步、`0x06` 异常快返与 `10ms` 帧间隔)
- Owner: `components/modbus_rtu/modbus_rtu.c`（`s_bus_mutex` 保护 UART 半双工事务，`MODBUS_BUS_LOCK_TIMEOUT_MS = 1000U`；`s_relay_desired`/`s_relay_synced` 区分期望继电器态与硬件已同步态；内部静态平行数组 `s_dev_backoff[]` 维护离线退避，不改动 `modbus_dev_t` 公共 ABI）
- States: `UNINIT`(`s_bus_mutex == NULL`) `SIM_MODE`(`CONFIG_GATEWAY_SIMULATE_SENSOR=y`) `RS485_READY`(硬件 UART 就绪；`CONFIG_GATEWAY_RS485_DE_PIN >= 0` 时启用 `UART_MODE_RS485_HALF_DUPLEX`)；各从站轮询态分 `ONLINE`/`PROBING` 与 `OFFLINE_BACKOFF`(`err_cnt >= 5`, 步长 `2 -> 4 -> 8 -> 16` 周期)
- 核心不变量: `modbus_get_relay_state()` 始终返回期望继电器态 `s_relay_desired`（防上电待同步期间 `set_interval` 误将 `relay=1` 覆写为 `0`）；上电补偿重试仅在从站 `0x01` 非退避周期执行，绝不击穿离线退避。
- 并发/防重/取消/幂等: `modbus_read_registers()`（Core 1）与 `modbus_write_single_register()`（Core 0）通过 `s_bus_mutex` 序列化完整「清缓冲 → 发送 → 等待发送完成 → 接收校验」事务，超时 `1000ms` 快速返回避免饿死 TWDT；`s_relay_desired`/`s_relay_synced` 采用 `_Atomic bool` 并在 `s_bus_mutex` 内完成状态读写与总线写入（`modbus_set_desired_relay_state()` 与 `modbus_poll_all()` 的 `modbus_sync_desired_relay_if_needed()` 均在持锁后重检 `!s_relay_synced` 并读最新 `s_relay_desired`，消除跨核 TOCTOU）；上电或 `factory_reset` 写入失败后置 `s_relay_synced=false`，由 `modbus_poll_all()` 在从站 `0x01` `skip_remaining == 0` 周期按需补偿 `0x06` 写入；在线从站帧间静默收敛至 `10ms`，处于 `OFFLINE_BACKOFF` 的从站跳过总线读与末尾 `10ms` 帧间延时，避免阻塞 `set_relay`。
- 恢复: `0x03`/`0x04` 读寄存器与 `0x06` 写单寄存器均采用两段式读取（先收 3 字节帧头，遇 `func | 0x80` / `0x86` 异常响应仅补读 2 字节 CRC 即返回 `ESP_ERR_INVALID_RESPONSE` 并释放互斥锁）；离线从站到期探测成功立即清零 `err_cnt` 与退避状态恢复正常轮询；`modbus_rtu_init()` 重置从站在线态、错误计数、退避状态与继电器同步标志。
- 跃迁: `RS485_READY` + `read/write` -> 持锁事务 -> 正常/异常/超时/CRC错均经 `unlock` 释放 `s_bus_mutex`；`ONLINE` + 连续失败 5 次 -> `OFFLINE_BACKOFF`；`OFFLINE_BACKOFF` + 到期探测成功 -> `ONLINE`
- 错误码: `ESP_ERR_INVALID_ARG`(空指针或寄存器数越界)、`ESP_ERR_TIMEOUT`(获取互斥锁或 UART 读取超时)、`ESP_ERR_INVALID_RESPONSE`(从站异常帧 `func|0x80` 或帧头不匹配)、`ESP_ERR_INVALID_CRC`(CRC16 校验失败)

### 模块: `ble_gateway` (NimBLE LE SC-Only 安全传输、双 GATT 服务、Core 0 `ble_tx_task` 序号精确 `NOTIFY_TX` 与禁用桩)
- Owner: `components/ble_gateway/ble_gateway.c` + `ble_gatt_svr.c` + 纯 C11 `ble_prov_core.c`（独立 `s_ble_mutex`、高优先级控制 TX 队列 `s_ctrl_tx_queue` 深度 8、合并限流调度器 `ble_notify_sched_t`、Core 0 `ble_tx_task`、单调 `s_ops_ack_seq`/`s_latest_ops_ack_target_seq`/`s_inflight_ops_ack_seq`/`s_completed_ops_ack_seq` 与 `s_notify_tx_sem`；零反向依赖 `net_mqtt`/`edge_storage`/`gateway_ui`/`main/`）
- States: 启用态 `DISABLED`(`CONFIG_GATEWAY_BLE_ENABLE=n` 零开销桩或启动内存门限不足跳过) / `ENABLED`；维护窗口态 `BLE_WINDOW_NONE` / `BLE_WINDOW_REMOTE` / `BLE_WINDOW_PHYSICAL`；连接态 `DISCONNECTED` / `CONNECTED(conn_handle, conn_gen)`
- 核心不变量: `BLE_PROV_MAX_JSON_LEN` 严守蓝牙 ATT `512B` 属性上限；仅 `PHYSICAL` 窗口允许新配对且无静态 Passkey；`Ops Ack` 仅在入队成功后提交目标序号，全早退分支与断连/重置均推进 `s_completed_ops_ack_seq` 防止 `ble_gateway_wait_notify_tx()` 误唤醒或死等。
- 并发/防重/取消/幂等: `ble_gateway_init()` 先检查 `heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) >= CONFIG_GATEWAY_BLE_MIN_INTERNAL_BLOCK_KB`，不足则跳过返回 `ESP_ERR_NO_MEM` 不 abort；LE SC-Only（`DISPLAY_ONLY`、`sm_sc=1`、`sm_mitm=1`、`sm_bonding=1`、无静态 Passkey），仅 `PHYSICAL` 窗口允许新配对/重复配对并以 `esp_random()` 生成 6 位一次性 Passkey 经 `passkey_display_cb` 显示；`REMOTE` 窗口可升级为 `PHYSICAL`，反之不可；GATT Write 回调非阻塞，超长返 `BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN`，队满返回 `BLE_ATT_ERR_INSUFFICIENT_RES`；Core 0 `ble_tx_task` 每 `<=500ms` 喂 TWDT 20s，校验 `(conn_handle, conn_gen)`、CCCD 与实测 `ble_att_mtu - 3` 后调用 `ble_gatts_notify_custom()`（低 MTU 23B 自动降级合法短 JSON 防截断）；`ble_gateway_send_ops_ack()` 仅在 `xQueueSend == pdTRUE` 后更新 `s_latest_ops_ack_target_seq`，`BLE_GAP_EVENT_NOTIFY_TX`、未连接/未订阅跳过、MTU/OOM/`notify_custom != 0` 全早退分支均推进 `s_completed_ops_ack_seq` 并释放 `s_notify_tx_sem`，`DISCONNECT` 与 `ble_on_reset()` 将完成序号直接对齐至最新目标序号，使 `ble_gateway_wait_notify_tx()` 精确等待而不被前序 ACK 提前唤醒或异常死等；严禁打印 `Prov Write` 原文。
- 恢复: 配对结束、断连或窗口关闭立即清除 Passkey；窗口到期仅停广播与新配对，不强断已认证连接；连接断开后若窗口仍未到期自动恢复广播；`ble_gateway_unpair_all()` 清除全部绑定并断开当前连接。
- 跃迁: `BLE_WINDOW_NONE` + `open_window(REMOTE/PHYSICAL)` -> 开启广播；`REMOTE` + `open_window(PHYSICAL)` -> `PHYSICAL`；窗口到期/`close_window()` -> `BLE_WINDOW_NONE`；`CONNECT` -> 递增 `conn_gen` + MTU Exchange(247B)；`DISCONNECT` -> 清理 CCCD 并按窗口态恢复广播
- 错误码: `ESP_ERR_NO_MEM`(内部连续块不足跳过初始化 / 控制 TX 队列满)、`ESP_ERR_INVALID_STATE`(未启用或尝试从 `PHYSICAL` 降级 `REMOTE`)、`ESP_ERR_INVALID_ARG`、`ESP_ERR_TIMEOUT`(`wait_notify_tx` 或取锁超时)；GATT 层 `BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN`、`BLE_ATT_ERR_INSUFFICIENT_RES`、`BLE_ATT_ERR_INSUFFICIENT_AUTHEN`

### 模块: `prov_txn` (纯 C11 两阶段配网事务状态机、`tx_id`、MQTT 凭据安全合并与错误码表)
- Owner: `main/prov_txn.c`（纯 C11 零 ESP-IDF/NimBLE 依赖，维护 `prov_txn_t` 状态、单调 `tx_id`、旧配置快照 `old_cfg` 与目标配置 `target_cfg`，含可选 `mqtt_username`/`mqtt_password`）
- States: `IDLE` / `VALIDATING` / `TRIAL_CONNECTING` / `MQTT_VERIFIED` / `COMMIT` / `FORCE_COMMIT` / `ROLLBACK` / `RECOVERING`
- 核心不变量: 非 `IDLE` 拒绝重入不破坏现役事务；忽略 `diag->tx_id != txn->tx_id` 过期链路事件；切换新 `mqtt_uri` 而未传账密时必须自动清空旧 `mqtt_username`/`mqtt_password` 防止旧凭据跨 Broker 泄露。
- 并发/防重/取消/幂等: 由 Core 0 `prov_worker_task` 单线程独占驱动；非 `IDLE` 时重入 `prov_txn_begin()` 返回 `PROV_ERR_PROV_BUSY` 且不破坏现役事务；`prov_txn_on_link_update()` 严格忽略 `diag->tx_id != txn->tx_id` 的旧链路事件；`merge_target_config()` 中 `has_mqtt_username`/`has_mqtt_password` 为真则覆盖（含空串清空），未传时仅在 `mqtt_uri` 未变更时继承旧凭据、变更 `mqtt_uri` 时自动清零旧账密；`prov_txn_format_status_json()` 按实测 `att_mtu` 自动防截断（23B 降级 `<=15B` 合法 JSON）。
- 恢复: `TRIAL_CONNECTING` 命中 Wi-Fi/MQTT 错误或超时、或 `COMMIT` 写入 NVS 失败均转 `ROLLBACK`，调用 `prov_txn_start_recovery()` 分配新 `tx_id` 进入 `RECOVERING` 恢复旧网快照，恢复成功或超时后回到 `IDLE` 并通知开上行闸门（`recovered=true/false`）。
- 跃迁: `IDLE` + `begin(合法)` -> `TRIAL_CONNECTING`(或 `PHYSICAL`+`force_save` -> `FORCE_COMMIT`)；`TRIAL_CONNECTING` + `GOT_IP&&MQTT&&SUBACK` -> `MQTT_VERIFIED` -> `COMMIT` -> `IDLE`(`APPLIED`)；`TRIAL_CONNECTING`/`COMMIT` + 失败 -> `ROLLBACK` -> `RECOVERING` -> `IDLE`(`FAILED`)
- 错误码: 严格对齐 `specs/v1.4/design.md §2.3.4`（`INVALID_*`、`WINDOW_REQUIRED`、`PHYSICAL_WINDOW_REQUIRED`、`PROV_BUSY`、`OTA_PENDING_VERIFY`、`OTA_IN_PROGRESS`、`SIM_OFFLINE`、`WIFI_*`、`DHCP_TIMEOUT`、`MQTT_*`、`NVS_COMMIT_FAILED`）

## 登记模板（按需追加）

```markdown
### 模块: [名称]
- Owner: [文件路径/单例]
- States: `A`(说明) `B`(说明)
- 核心不变量: [跨入口必须恒成立的计数/指针/锁序/幂等约束]
- 并发/防重/取消/幂等: [一句话]
- 恢复: [中断时如何还原]
- 跃迁: `A` + [触发] -> `B`；`A` + [失败] -> `FAIL`(`ERR_XXX`)
- 错误码: `ERR_XXX`: 触发条件；调用方/界面表现；日志级别
```

> 状态切片是实现依据，不是正确性证明；正确性仍由测试与运行证据证明。
