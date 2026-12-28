# Design & Architecture Notes: esp32-s3-edge-gateway v1.4

> 本文件记录 `v1.4` 里程碑（NimBLE 安全动态配网、自定义 GATT 遥测/运维服务、Wi-Fi/BLE 共存与资源审计）的问题背景、安全与协议边界、事务状态机、备选方案取舍（Why Not）、跨模块排雷及验收矩阵。
> 最终确定的目标态执行清单见 [tasks.md](tasks.md)；规划规范见 [.agents/skills/plan-tasks/SKILL.md](../../.agents/skills/plan-tasks/SKILL.md)。
> 代码现状基于 `v1.3` 合并基线（`origin/master` `ca69d75`），实施各子任务前须按 `CORE.md` Step 2 核对现场。

## 1. 背景与现状痛点

`v1.0`–`v1.3` 已完成双核 FreeRTOS 调度、NOR Flash 环形缓存 v3、异步 Syslog、双通道 MQTT（QoS0/QoS1）、HMAC-SHA256 下行鉴权、双槽防变砖 OTA 回滚与控制面低延迟优化。面向真实工业现场部署，仍存在三个核心缺口：

| 痛点 / 缺口 | 现状位置 | 影响 |
|---|---|---|
| 网络凭据编译期硬编码 | `sdkconfig.defaults`（`CONFIG_GATEWAY_WIFI_*`、`CONFIG_GATEWAY_MQTT_*`）由 `main/app_main.c` 直接传入 `net_mqtt_start()` | 现场更换路由器或 Broker 必须重编烧录，无法零代码交付 |
| 缺少近场无网运维通道 | 仅支持云端 MQTT 下行控制（`cmd_handler`）与本地 ILI9341 4 键浏览 | Wi-Fi/Broker 失联时，现场工程师无法通过手机读取诊断、下发运维指令或重新配网 |
| 缺少 Wi-Fi/BLE 共存与内部内存碎片审计 | 未启用蓝牙协议栈，`get_status` 仅返回总 `min_free_heap`（混含 PSRAM 与内部 SRAM，无最大连续块与 DMA 堆指标） | 无法量化开启 NimBLE 后的内部 SRAM 碎片、DMA 堆余量与射频共存对 MQTT 延迟的影响 |

### 1.1 基线代码中必须正视的约束（规划期核对结论）

| 现场事实 | 位置 | 对 v1.4 的约束 |
|---|---|---|
| Wi-Fi 断连事件不携带任何事务标识，且 `WIFI_EVENT_STA_DISCONNECTED` 中无条件立即 `esp_wifi_connect()` | `net_mqtt.c` `wifi_event_handler()` | 无法靠“事件带 `tx_id`”过滤旧 Wi-Fi 事件，必须设计显式切换握手并抑制自动重连（§2.3.3） |
| 未调用 `esp_wifi_set_storage()`，默认 `WIFI_STORAGE_FLASH` | `net_mqtt_start()` | 每次 `esp_wifi_set_config()` 都会把凭据写入 NVS `nvs.net80211`，试连凭据会落盘且增加擦写 |
| `mqtt_upload` 收到 PUBACK 即 `edge_cache_ack()` 删除缓存 | `telemetry_service.c` | 试连期间若放行上行，离线缓存会被回放到未验证 Broker 并永久删除（§2.3.2） |
| 按键为 `GPIO_INTR_NEGEDGE`，按下瞬间即翻页/唤醒，且按键 BSP 仅在 `CONFIG_GATEWAY_UI_ENABLE=y` 时编译 | `ui_bsp.c`、`gateway_ui.c` `ui_ctrl_task()`（Core 1） | 长按检测必须改为“释放沿判定短按、按住计时判定长按”；BLE 功能依赖 UI（§2.6.1） |
| `get_status` 回执已含约 20 个字段与嵌套 `stack_hwm` | `cmd_handler.c` | 叠加 §2.6 新字段后约 600B+，即便 MTU=247 单条 Notify 也装不下（§2.4.3） |
| `factory_reset` 对 `"gw_cfg"` 执行 `nvs_erase_all()` | `edge_config.c` `edge_config_reset()` | 网络凭据若放在 `"gw_cfg"`，远程 `factory_reset` 会令现场设备回落编译默认网络而失联（§2.5.1） |
| NVS 分区仅 `0x6000`（6 页，其中 1 页保留） | `partitions.csv` | 需要容纳 NimBLE 绑定、PHY 校准、`gw_sys/boot_id`、`gw_sec`、`gw_cfg`、`gw_net`，须做余量审计 |

## 2. 目标架构与核心边界设计

### 2.1 整体数据流与零循环依赖边界

延续 `v1.2`「组件单向解耦 + 回调注入」架构，新增独立组件 `components/ble_gateway/` 与 `main/` 内纯 C 事务模块 `prov_txn`，**严禁 `ble_gateway` 反向依赖 `net_mqtt`、`edge_storage`、`gateway_ui` 或 `main/`**，跨组件协同全部由 `main/app_main.c` 通过回调与轻量数据结构编排。

职责单一归属：

| 模块 | 唯一职责 | 不负责 |
|---|---|---|
| `ble_prov_core`（`components/ble_gateway`，纯 C11） | 配网 JSON 严格解析与字段校验、MQTT URI 校验、Notify 合并限流与 MTU 选型 | 事务状态、`tx_id`、网络操作 |
| `prov_txn`（`main/prov_txn.c`，纯 C11） | 配网事务状态机、`tx_id` 分配、前置互斥条件、窗口权限判定、错误码归类 | 解析 JSON、调用 ESP-IDF API |
| 配网 worker（`main/app_main.c`，Core 0） | 驱动 `prov_txn`、调用 `net_mqtt_reconfigure()` / `edge_net_config_save()`、回传 `Prov Status` | 业务命令执行 |
| `net_mqtt` | 执行 Wi-Fi/MQTT 切换握手、上行闸门、按 `tx_id` 过滤 MQTT 事件、上报链路诊断 | 决定成功/失败与回滚 |

```mermaid
flowchart LR
    Phone["手机 nRF Connect / BLE App"]

    subgraph BLE["components/ble_gateway (Core 0)"]
        GAP["ble_gateway.c\nLE SC-Only 配对 / 窗口权限 / ble_tx 任务"]
        GATT["ble_gatt_svr.c\nProvisioning + Telemetry/Ops\n特征值权限 & MTU 保护"]
        CORE["ble_prov_core.c (纯 C11)\nJSON 校验 / URI 校验 / Notify 限流"]
    end

    subgraph App["main/ 编排与控制面 (Core 0)"]
        APP["app_main.c\n配网 worker & 窗口编排"]
        TXN["prov_txn.c (纯 C11)\n事务状态机 / tx_id / 互斥前置"]
        CMD["cmd_handler.c (cmd_task)\n入口认证解耦 + BLE 命令白名单"]
        TEL["telemetry_service.c\n状态快照推送"]
    end

    subgraph Lower["底层组件"]
        NVS["edge_storage (edge_config.c)\nNVS gw_net 版本化原子 Blob"]
        NET["net_mqtt\n切换握手 / 上行闸门 / 链路诊断"]
        UI["gateway_ui\n长按 3s 物理窗口 / Passkey 显示"]
    end

    Phone <-->|"BLE LE SC 加密 / GATT"| GATT
    GATT <--> CORE
    GAP <--> GATT
    GAP -->|"prov_submit_cb"| APP
    APP <--> TXN
    APP -->|"prov_status_notify"| GAP
    APP -->|"tx_id 试连 / 回滚 / 上行闸门"| NET
    APP -->|"验证通过原子提交"| NVS
    UI -->|"长按 3s (投递至 Core 0)"| APP
    APP -->|"open_window(PHYSICAL/REMOTE)"| GAP
    GAP -->|"passkey_display_cb"| APP
    APP -->|"显示一次性 Passkey"| UI
    GAP -->|"BLE 已认证指令 + conn_handle/gen"| CMD
    CMD -->|"投递至 BLE TX 队列"| GAP
    TEL -->|"非阻塞更新状态快照"| GAP
```

**v1.4 范围约束**：`CONFIG_GATEWAY_BLE_ENABLE` 在 Kconfig 中 `depends on GATEWAY_UI_ENABLE`。物理维护窗口入口（按键）与一次性 Passkey 显示（ILI9341）都依赖 UI；无 UI 构建的 BLE 安全入口列为后续版本议题。

### 2.2 BLE 安全模型与入口认证解耦（P0）

Wi-Fi 密码与运维控制指令不能依赖“附近的人才能连接”的弱假设。

#### 2.2.1 配对与绑定

- **仅 LE Secure Connections**：启用 SC-Only，拒绝 Legacy Pairing 与 Just Works（无 MITM）配对；敏感特征值统一要求 `ENC | AUTHEN`。
- **一次性动态 Passkey（物理在场证明）**：IO Capability 设为 `DISPLAY_ONLY`；每次配对请求由 `esp_random()` 生成 6 位 Passkey，经 `passkey_display_cb` 由 `app_main` 转交 `gateway_ui` 在 ILI9341 上显示（自动唤醒息屏），配对结束或窗口关闭即清除。**固件中不存在任何静态 Passkey**，Kconfig 不提供 Passkey 配置项。
- **新配对仅在物理窗口内允许**：非 `PHYSICAL` 窗口期间收到配对请求一律拒绝（`BLE_SM_ERR_PAIR_NOT_SUPP` / 断开），已绑定设备可凭既有 LTK 重加密连接。
- **绑定存储**：NimBLE 绑定信息持久化在 NimBLE 自有 NVS 命名空间（`CONFIG_BT_NIMBLE_NVS_PERSIST=y`），最大绑定数由 `CONFIG_BT_NIMBLE_MAX_BONDS` 限制；`factory_reset` **不清除绑定**，撤销所有绑定仅能通过物理窗口内的 BLE `ble_unpair_all` 指令执行。

#### 2.2.2 维护窗口来源 × 能力矩阵

| 能力 | 无窗口 | `REMOTE` 窗口（MQTT `ble_adv`，HMAC 鉴权） | `PHYSICAL` 窗口（按键长按 3s / 无网络配置首次启动） |
|---|---|---|---|
| BLE 广播（可发现） | 关闭 | 开启 | 开启 |
| 新设备配对绑定 | 拒绝 | **拒绝** | 允许（一次性 Passkey） |
| 已绑定设备重连 | 不可发现（已存在连接保持至断开） | 允许 | 允许 |
| `Device Status` 读取 / 订阅 | 已有连接可用 | 允许 | 允许 |
| `Prov Write`（两阶段试连） | 拒绝 `WINDOW_REQUIRED` | 允许 | 允许 |
| `Prov Write` `force_save: true` | 拒绝 | 拒绝 `PHYSICAL_WINDOW_REQUIRED` | 允许 |
| Ops 白名单常规指令（§2.2.3） | 已有连接可用 | 允许 | 允许 |
| `net_reset` / `ble_unpair_all` | 拒绝 | 拒绝 `PHYSICAL_WINDOW_REQUIRED` | 允许 |

- 窗口默认时长 `CONFIG_GATEWAY_BLE_ADV_TIMEOUT_S`；到期仅停止广播与新配对能力，不强制断开已认证连接。
- 窗口类型由 `app_main` 在调用 `ble_gateway_open_window(type, timeout_s)` 时指定，`ble_gateway` 只记录与判定，不自行升级窗口等级。`REMOTE` 窗口内长按按键可升级为 `PHYSICAL`，反之不可。
- **首次启动**：BLE 构建且 `gw_net` 无有效配置时，启动后自动打开一次 `PHYSICAL` 窗口（上电本身即物理在场，且配对仍需查看 LCD Passkey）。

#### 2.2.3 BLE 来源命令白名单

BLE 入口绕过 MQTT HMAC，因此按来源限定可执行指令：

| 指令 | MQTT 来源 | BLE 来源 |
|---|---|---|
| `get_status`、`set_interval`、`set_relay`、`reboot` | 允许 | 允许 |
| `ble_adv` | 允许（开/关 `REMOTE` 窗口） | 仅允许 `enable:false`（主动关闭窗口） |
| `ota`、`rollback`、`factory_reset` | 允许 | 拒绝 `ble_cmd_forbidden` |
| `net_reset`、`ble_unpair_all` | 拒绝 `unknown_cmd` | 仅 `PHYSICAL` 窗口内允许 |

- `source` 字段只能由入口函数（`cmd_handler_on_mqtt_cmd()` / `cmd_handler_on_ble_cmd()`）写入 `cmd_message_t`，**严禁从 JSON 载荷解析来源**，杜绝伪造。
- **控制面认证与执行解耦**：MQTT 入口继续走 `cmd_auth_verify()`（HMAC-SHA256 + `ts` 时间窗 + 16 槽 `nonce` 防重放）；BLE 入口走 BLE Session Auth（LE SC 认证链路 + 特征值权限 + 窗口权限 + 白名单）。两条入口通过后统一进入 `s_cmd_queue` → `handle_single_command()`，避免维护两套业务代码。

### 2.3 两阶段配网事务状态机与 `tx_id` 事件隔离（P0）

ESP32-S3 单 STA 切换新 Wi-Fi 会破坏原有网络连接，失败时必须显式执行**回滚并重连旧网**，且必须防止旧链路的迟到事件误判新事务、防止试连期间的业务流量泄露。

```mermaid
stateDiagram-v2
    [*] --> IDLE
    IDLE --> VALIDATING: Prov Write
    VALIDATING --> IDLE: 校验失败 / 前置互斥不满足 -> Notify FAILED(err)
    VALIDATING --> FORCE_COMMIT: force_save=true 且 PHYSICAL 窗口
    VALIDATING --> TRIAL_CONNECTING: 快照旧配置, 关闭上行闸门, 分配 tx_id, 切换新配置
    TRIAL_CONNECTING --> MQTT_VERIFIED: GOT_IP && MQTT_CONNECTED && SUBACK (tx_id 匹配)
    TRIAL_CONNECTING --> ROLLBACK: 错误码命中或试连超时
    MQTT_VERIFIED --> COMMIT: 原子写入 gw_net Blob
    COMMIT --> IDLE: 打开上行闸门 -> Notify APPLIED
    COMMIT --> ROLLBACK: NVS 写入失败
    FORCE_COMMIT --> IDLE: 写入 gw_net 并切换, 打开上行闸门 -> Notify SAVED_UNVERIFIED
    ROLLBACK --> RECOVERING: 恢复旧配置快照, 分配新 tx_id, 重连旧网
    RECOVERING --> IDLE: 旧网恢复 -> Notify FAILED(err, recovered=true)
    RECOVERING --> IDLE: 恢复超时 -> Notify FAILED(err, recovered=false)
```

#### 2.3.1 成功判据与前置互斥

1. **成功判据**：`tx_id` 匹配下的 `GOT_IP && MQTT_CONNECTED && SUBACK`，由 `net_mqtt_get_link_diag()` 提供原始链路态（不受上行闸门影响），不等待云端业务应答。
2. **前置互斥（`prov_txn` 在 `VALIDATING` 统一判定）**：

| 条件 | 错误码 | 原因 |
|---|---|---|
| 已有事务处于非 `IDLE` 态 | `PROV_BUSY` | 防重入 |
| 固件处于 `PENDING_VERIFY` | `OTA_PENDING_VERIFY` | 试连会拖延 `ota_self_test` 的 Wi-Fi 就绪判据，可能误触发固件回滚 |
| `edge_ota_task` 正在下载 | `OTA_IN_PROGRESS` | 切网会打断 OTA |
| `net_mqtt_is_sim_offline()` 为真 | `SIM_OFFLINE` | 仿真断网会导致假失败 |

   反向互斥：事务非 `IDLE` 期间，`cmd_handler` 拒绝 `ota` / `rollback`（`prov_in_progress`）。

#### 2.3.2 试连期上行闸门（防数据泄露与缓存丢失）

- 进入 `TRIAL_CONNECTING` 前 worker 调用 `net_mqtt_set_uplink_gate(false)`；闸门关闭期间：
  - `net_mqtt_is_connected()` / `net_mqtt_has_broker_ack()` 对业务返回 `false`，`mqtt_live` / `mqtt_upload` 自然按离线路径写入 Flash 缓存，**不会产生 PUBACK，也不会 `edge_cache_ack()`**；
  - `MQTT_EVENT_DATA` 下行命令一律丢弃，杜绝未验证 Broker 下发指令；
  - 订阅（SUBSCRIBE/SUBACK）照常进行，用于成功判据。
- 仅在 `COMMIT` / `FORCE_COMMIT` 成功或 `RECOVERING` 结束（无论恢复与否）时重新打开闸门。

#### 2.3.3 Wi-Fi / MQTT 切换握手（替代“事件带 `tx_id`”假设）

Wi-Fi 事件无法携带事务标识，`net_mqtt_reconfigure(cfg, tx_id)` 在 worker 上下文按以下顺序执行，单步等待均 `<= 500ms` 分片并喂 TWDT：

1. 置位 `s_switching`，`wifi_event_handler` 在该标志期间**不执行自动 `esp_wifi_connect()`**，DISCONNECTED 仅记录 reason；
2. 在 worker 上下文 `esp_mqtt_client_stop()` + `esp_mqtt_client_destroy()` 旧客户端（严禁在 MQTT 事件回调中 destroy）；
3. `esp_wifi_disconnect()`，等待本次主动断开对应的 `DISCONNECTED`（`reason = WIFI_REASON_ASSOC_LEAVE`）被消费或超时；
4. 在 `s_net_cfg_mutex` 保护下更新 `s_broker_uri` / `s_client_id` / `s_tx_id`（事件回调只读快照），`esp_wifi_set_config()`；
5. 清除 `s_switching`，`esp_wifi_connect()`；`GOT_IP` 后以 `handler_args = (void *)(uintptr_t)tx_id` 创建新 MQTT 客户端，事件回调中 `handler_args != s_tx_id` 的事件一律忽略。

配套约束：
- `net_mqtt_start()` 在 `esp_wifi_init()` 之后调用 `esp_wifi_set_storage(WIFI_STORAGE_RAM)`，**`gw_net` 是凭据唯一可信源**，试连凭据永不落入 Wi-Fi 驱动 NVS。
- 试连阶段 Wi-Fi 重连采用有限次数 + 退避；`TRIAL_CONNECTING` 总时长受 `CONFIG_GATEWAY_PROV_TRIAL_TIMEOUT_S` 约束，`RECOVERING` 受 `CONFIG_GATEWAY_PROV_RECOVER_TIMEOUT_S` 约束（默认值在 4.4 真机实测后校准，不作为硬性验收常数）。
- `RECOVERING` 超时后（`recovered=false`）运行态保持旧配置，`net_mqtt` 恢复常规无限退避重连，事务回到 `IDLE`。

#### 2.3.4 错误码表（`Prov Status` Notify 唯一口径）

| 分类 | 错误码 | 来源映射 |
|---|---|---|
| 校验 | `INVALID_JSON`、`INVALID_FIELD`、`INVALID_SSID`、`INVALID_PASSWORD`、`INVALID_URI` | `ble_prov_core` |
| 权限 / 互斥 | `WINDOW_REQUIRED`、`PHYSICAL_WINDOW_REQUIRED`、`PROV_BUSY`、`OTA_PENDING_VERIFY`、`OTA_IN_PROGRESS`、`SIM_OFFLINE` | `prov_txn` |
| Wi-Fi | `WIFI_AUTH_FAILED` | reason `2`、`15`（4WAY_HANDSHAKE_TIMEOUT）、`202`（AUTH_FAIL）、`204`（HANDSHAKE_TIMEOUT） |
| Wi-Fi | `WIFI_NO_AP_FOUND` | reason `201`、`210`、`211`、`212` |
| Wi-Fi | `WIFI_CONNECT_TIMEOUT` / `DHCP_TIMEOUT` | 无 reason 命中且超时 / 已关联但无 `GOT_IP` |
| MQTT | `MQTT_DNS_FAILED`、`MQTT_CONNECT_TIMEOUT`、`MQTT_TLS_FAILED`、`MQTT_AUTH_FAILED` | `esp_mqtt_error_codes_t`（`ESP_ERR_ESP_TLS_*`、CONNACK refused not authorized 等） |
| 存储 | `NVS_COMMIT_FAILED` | `edge_net_config_save()` |

- WPA2 下密码错误常表现为握手超时而非 `AUTH_FAIL`，因此 `WIFI_AUTH_FAILED` 语义为“认证失败（含握手超时）”；reason 映射表实现于 `net_mqtt` 并在 `ai-workflow/STATES.md` 登记。
- 成功态 Notify：`APPLIED`（已验证并提交）、`SAVED_UNVERIFIED`（`force_save` 路径）。

### 2.4 ATT MTU 边界与 BLE ↔ `cmd_handler` 异步竞态防护（P0）

#### 2.4.1 ATT MTU 协商与防截断

- 建立连接后主动发起 MTU Exchange（目标 `247B`），但绝不假设协商必然成功（兼容默认 `ATT MTU = 23B`，有效 Notify 仅 `20B`）。
- 每次发送 Notify 前动态检查 `eff_mtu = ble_att_mtu(conn_handle) - 3`：若完整快照 JSON（`<= 240B`）超过 `eff_mtu`，自动降级发送精简摘要，或返回明确错误提示客户端协商更大 MTU，**严禁静默截断 JSON**。
- 完整诊断信息始终可通过 `Device Status` `READ`（GATT Long Read / Read Blob）完整获取。
- `Prov Write` / `Ops Command` 支持 GATT Long Write（带单帧与总长度上限校验），超长直接返回 `BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN`。

#### 2.4.2 跨任务异步竞态与 `conn_handle + conn_gen`

- `cmd_message_t` 扩展字段：`source`（`CMD_SRC_MQTT` / `CMD_SRC_BLE`）、`conn_handle`、`conn_gen`（每次新 BLE 连接单调递增，防止断开重连复用相同 `conn_handle` 导致回执错发给新手机）、`window_type`（入队时快照）、`payload_len`、`payload`。
- **线程安全边界**：`cmd_task` 严禁直接调用 NimBLE API，仅将执行回执投递到 `ble_gateway` 内部有界 TX 队列；由 Core 0 专用 `ble_tx` 任务（`<= 500ms` 分片等待并喂 TWDT）校验 `(conn_handle, conn_gen)` 仍在线且已订阅 CCCD 后执行 `ble_gatts_notify_custom()`。
- **传输层与业务层确认分离**：GATT Write 回调调用 `cmd_handler_on_ble_cmd()` 返回 `esp_err_t`；`s_cmd_queue` 已满时立即返回 `BLE_ATT_ERR_INSUFFICIENT_RES`，**绝不返回 `0` 静默丢弃**；入队成功后由 `Ops Ack` Notify 返回业务结果。
- **断开期间策略**：命令入队后手机断开，业务命令仍完整执行，回执因连接代次不匹配而丢弃；手机重连后可读 `Device Status` 或重新 `get_status` 查询最终状态。

#### 2.4.3 `Ops Ack` 短回执 + `Ops Result` 长结果

- `Ops Ack`（`NOTIFY`）只携带短回执 `{"req_id":"...","ok":true|false,"err":"...","more":true|false}`，保证 23B 以外的常见 MTU 下单帧可达；23B MTU 下降级为仅 `req_id` 截短哈希 + `ok` 的定长二进制摘要。
- 完整结果（如 `get_status` 全量 JSON）写入 `Ops Result` 特征值（`READ_ENC | READ_AUTHEN`，支持 Long Read），按 `(conn_gen, req_id)` 缓存最近一条结果，上限由实现常量约束（目标 `<= 1KB`）；`more:true` 提示客户端读取。
- **BLE 来源的 `reboot`**：等待 `Ops Ack` Notify 发送完成事件（`BLE_GAP_EVENT_NOTIFY_TX`）或超时后再重启，对齐 MQTT 来源“等 PUBACK 后重启”的语义。

### 2.5 NVS 版本化原子 Blob、JSON 解析与 MQTT URI 校验

#### 2.5.1 NVS 版本化原子存储（守住不变量 #3）

- 保持既有 `gateway_config_t`（`poll_interval_ms`、`relay_state`）与 `"gw_cfg"` 命名空间 ABI 不变。
- 网络凭据存放于**独立命名空间 `"gw_net"`、单键 `"net_cfg"`**，单次 `nvs_set_blob()` + `nvs_commit()`，仅当新旧 Blob 字节不同才写入，杜绝多键半写入断电撕裂。`"gw_net"` 与 `"gw_cfg"` 同属低频参数层，遵守同一“变化才提交”规则。
  ```c
  typedef struct {
      char uri[128];
      char client_id[64];
  } gateway_mqtt_cfg_t;

  typedef struct {
      uint32_t           magic;         /* 0x47574E43 "GWNC" */
      uint16_t           version;       /* 当前 = 1 */
      uint16_t           reserved;
      char               wifi_ssid[33]; /* 1..32B + '\0' */
      char               wifi_pass[65]; /* 0 / 8..63 可打印 ASCII / 64 hex + '\0' */
      gateway_mqtt_cfg_t mqtt;
      uint8_t            has_wifi;
      uint8_t            has_mqtt;
      uint8_t            pad[4];        /* 显式填充，消除 crc32 前的隐式填充 */
      uint32_t           crc32;         /* 覆盖 crc32 之前全部字节 */
  } gateway_net_config_t;

  _Static_assert(offsetof(gateway_net_config_t, crc32) == 304, "net_cfg layout");
  _Static_assert(sizeof(gateway_net_config_t) == 308, "net_cfg size");
  ```
- 构造 Blob 前必须整体 `memset(0)`，保证 CRC 与“字节比较”结果确定。`magic`/`version`/`crc32` 任一不符即视为无配置，回退编译默认值。
- **重置语义**：
  - `factory_reset`（MQTT）只清除 `"gw_cfg"`，**保留 `"gw_net"`、NimBLE 绑定、`"gw_sys"/"boot_id"` 与 `"gw_sec"`**，确保远程恢复出厂不会让现场设备失联；
  - `net_reset`（仅 BLE 来源且 `PHYSICAL` 窗口）擦除 `"gw_net"` 并以编译默认值触发一次 `net_mqtt_reconfigure()`。
- **存储与脱敏边界**：NVS Encryption / Flash Encryption 属于生产叠加层职责，开发/Wokwi 默认关闭；`wifi_pass` 严禁出现在 UART 日志、`edge_syslog`、`get_status`、`Ops Result` 或任何 BLE `READ`/`NOTIFY` 中。

#### 2.5.2 严格 JSON 解析（`ble_prov_core`）

- 严禁手写 `strstr`/`sscanf` 解析 JSON，复用 ESP-IDF 自带 `cJSON`；宿主机单测从 `$IDF_PATH/components/json/cJSON` 编入同一份源码，`IDF_PATH` 缺失时宿主机 C 套件明确失败（与现有“缺编译器即失败”策略一致）。
- cJSON 本身不检测重复键，解析后遍历对象 `child` 链表做逐键比较，命中重复键即拒绝。
- 字段类型校验：未知键、嵌套非法类型、`force_save` 非布尔一律拒绝。
- `ssid`：UTF-8 字节长度 1..32B，拒绝控制字符。
- `pass`（WPA 规则）：空串（开放网络）、8..63 字节可打印 ASCII 口令，或恰好 64 个十六进制字符（原始 PSK）；其余拒绝 `INVALID_PASSWORD`。`net_mqtt` 按“空 → `WIFI_AUTH_OPEN`，非空 → `WIFI_AUTH_WPA2_PSK` 阈值”设置 `authmode`。

#### 2.5.3 MQTT URI 语法校验

- 合法 scheme（`mqtt://`、`mqtts://`、`ws://`、`wss://`）、host 非空、可选 port `1..65535`、总长 `< 128B`、无空白/控制字符；生产模式可限制仅允许 TLS scheme。
- **Non-Goal（v1.4）**：MQTT username/password 与私有 CA 证书配网不在本版本范围，TLS 仅使用 ESP x509 证书包；`gateway_mqtt_cfg_t` 通过 `version` 升级扩展。

### 2.6 物理恢复入口、共存策略与完整内存诊断

#### 2.6.1 长按 3s 物理窗口（解决恢复死角）

- 明确区分**停止广播**（仅关闭可发现性以降低射频争用）与 **NimBLE Host 运行态**。
- PAGE 键改为 `GPIO_INTR_ANYEDGE`，`ui_ctrl_task` 利用既有 100ms 节拍读取电平：
  - **短按**在释放沿判定（按住时长 `< 3s`），执行原有翻页/唤醒语义（交互由“按下即翻页”变为“松开即翻页”）；
  - **长按**在按住达到 3s 时立即触发一次，且该次释放不再触发翻页；
  - 其余按键（NET/UP/DOWN）语义不变，不改 `diagram.json` 引脚映射。
- 长按回调运行在 Core 1 `ui_ctrl_task`，仅非阻塞投递事件到 Core 0（`app_main` 编排队列），由 Core 0 调用 `ble_gateway_open_window(PHYSICAL, ...)`。
- `gateway_ui` 新增 Passkey 覆盖层接口（显示 / 清除），由 `app_main` 转发 `passkey_display_cb`。

#### 2.6.2 Core 0 亲和性、射频共存与内存预算

- NimBLE Host 与 Controller 均固定 **Core 0**（`CONFIG_BT_NIMBLE_PINNED_TO_CORE_0=y`、`CONFIG_BT_CTRL_PINNED_TO_CORE_0=y`），`CONFIG_BT_NIMBLE_MAX_CONNECTIONS=1`，启用 `CONFIG_ESP_COEX_SW_COEXIST_ENABLE=y`。
- 固定 Core 0 仅降低对 Core 1 实时任务的直接调度竞争，不代表 2.4GHz 射频共存或总线争用消失，必须通过实测验证 Core 1 采样抖动与 MQTT 延迟。
- **启动内存门限**：`ble_gateway_init()` 前检查 `heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)` 不低于 `CONFIG_GATEWAY_BLE_MIN_INTERNAL_BLOCK_KB`，不足则跳过 BLE（`ble_enabled=false`，写 syslog），不 abort；默认值在 4.4 实测后校准。
- 在 3.4 Checkpoint 评估 `CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_EXTERNAL` 与 `CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP` 等 PSRAM 卸载手段对内部 SRAM 的收益（PSRAM 缺失时自动回退内部分配，保持 `CONFIG_SPIRAM_IGNORE_NOTFOUND=y`）。
- **NVS 余量审计**：3.4 Checkpoint 以 `nvs_get_stats()` 记录绑定写入前后 `used/free/total entries`。

#### 2.6.3 Notify 合并与优先级策略

- 周期遥测快照采用**最新值覆写合并**（受 `CONFIG_GATEWAY_BLE_NOTIFY_MIN_MS` 限流，默认 1000ms）。
- 关键状态事件（配网状态跃迁、Wi-Fi/MQTT 断连、继电器切换、OTA 状态变化）走高优先级通道立即入队，不被普通遥测饿死；队列满时周期快照丢旧保新，关键事件保留并记录丢包计数。

#### 2.6.4 完整内部内存诊断指标

`get_status` 向后兼容扩展：`internal_free_heap`、`internal_min_free_heap`、`internal_largest_block`、`internal_dma_free_heap`、`psram_free_heap`（分别对应 `heap_caps_get_free_size` / `get_minimum_free_size` / `get_largest_free_block` 的 `MALLOC_CAP_INTERNAL`、`MALLOC_CAP_DMA`、`MALLOC_CAP_SPIRAM`），以及 `ble_enabled`、`ble_connected`、`ble_advertising`、`ble_window`（`none` / `remote` / `physical`）、`prov_state`。

## 3. 备选方案取舍（Why Not）

1. **为什么选择自研 NimBLE GATT，而不是 ESP-IDF 原生 `wifi_provisioning`（Protocomm）？**
   - 原生 Provisioning Manager 已内置配网流程、安全会话（Sec1/Sec2）并支持自定义 Endpoint，纯交付场景可减少协议维护成本；但本网关需同时提供配网、事件驱动的 `Device Status` Notify、直通 `cmd_handler` 的 `Ops` 服务，并需要试连期上行闸门、两阶段回滚与纯 C 宿主机单测。选择原生 NimBLE 统一承载可精细掌控 GATT 权限、MTU 边界、Notify 队列与连接生命周期，同时在本设计中显式补齐 SC-Only、一次性 Passkey、窗口权限矩阵与命令白名单，承担完整的安全实现责任。
2. **为什么选择 NimBLE 而不是 Bluedroid？**
   - ESP32-S3 仅支持 BLE 5.0（无 Classic BT），NimBLE 可显著减少协议栈 Flash 与内部 DRAM 占用，降低与 Wi-Fi + TLS + LVGL 共存时的内部 SRAM 压力。
3. **为什么通过 `sdkconfig.defaults.ble` 叠加层启用 BLE，而不直接改写默认 `sdkconfig.defaults`？**
   - Wokwi 仿真不支持 ESP32-S3 BLE 射频；保留默认 `sdkconfig.defaults` 为 Wokwi 开箱基线，通过 `sdkconfig.defaults.ble`（仿照 `sdkconfig.defaults.prod`）管理蓝牙与共存选项，保证 Wokwi 零回归，并在 Checkpoint 强制校验 `default`、`ble`、`prod` 多套配置的编译与分区余量。
4. **为什么用一次性 LCD Passkey，而不是 Kconfig 静态 Passkey？**
   - 静态 Passkey 编入固件即对所有同批设备公开，且重复使用同一 Passkey 会使 LE SC Passkey Entry 的 MITM 保护被逐位推断削弱；设备自带 ILI9341，`DISPLAY_ONLY` + `esp_random()` 一次性 Passkey 天然构成物理在场证明。
5. **为什么网络凭据放在独立的 `"gw_net"` 而不是 `"gw_cfg"`？**
   - `factory_reset` 对 `"gw_cfg"` 整体 `nvs_erase_all()`；若凭据同处该命名空间，远程恢复出厂会令设备回落编译默认网络而失联。独立命名空间让“恢复业务参数”与“清除网络凭据（`net_reset`，需物理在场）”权限分离。
6. **为什么试连期关闭上行闸门，而不是让业务照常发布？**
   - 业务通道在 PUBACK 后立即删除 Flash 缓存；未验证 Broker 一旦接收，回滚后数据无法找回且已泄露。闸门期间业务按离线路径缓存，提交成功后由既有补传机制以 At-Least-Once 语义发往已验证 Broker。

## 4. 共存性能审计矩阵与功能验收标准

### 4.1 真机 Wi-Fi/BLE 共存性能审计矩阵（Hardware Gate）

| 测试场景 | 核心测量指标 | 验收关注点 |
|---|---|---|
| `BLE OFF`（基线） | MQTT P50/P95/P99、Internal Free/Min/Largest/DMA Heap、任务 `stack_hwm` | 建立无蓝牙基线 |
| `BLE Advertising` | MQTT 延迟增量、Internal Heap 增量、Core 1 采样抖动 | 广播期无明显抖动与断连 |
| `BLE Connected Idle` | MQTT 延迟、连接维持稳定性、任务栈水位 | 零 TWDT 复位、无异常断链 |
| `BLE Notify 1Hz`（默认 `NOTIFY_MIN_MS=1000`） | MQTT P50/P95/P99、BLE 端实收率、堆水位 | 满足延迟与内存安全余量 |
| `BLE Notify 5Hz`（临时 `NOTIFY_MIN_MS=200` 高压构建） | MQTT 尾延迟、丢包率、关键事件时延 | 高压下关键事件不饿死；另以默认构建 + 5Hz 状态变化源验证限流合并生效 |
| `BLE 配网重连` | 试连耗时、失败回滚恢复时间、内存峰值、试连期 `cache_pending` 只增不 ack | 零崩溃、旧网可恢复、无数据外泄 |
| `Wi-Fi 弱信号/断网` | MQTT 重连、Flash 缓存、BLE 运维可读可控 | 断网下 BLE 诊断仍可用 |

### 4.2 功能与异常验收场景

| # | 测试场景 | 预期结果 | 验证归口 |
|---|---|---|---|
| 1 | 首次启动（无 `gw_net` 配置） | 回退编译默认网络；BLE 构建自动打开一次 `PHYSICAL` 窗口 | 1.3 / 4.4 |
| 2 | 合法 Wi-Fi + MQTT 配置 | `GOT_IP && MQTT && SUBACK` 后原子写 `gw_net` 并 Notify `APPLIED`，重启自动生效 | 4.4 真机 |
| 3 | 错误 Wi-Fi 密码 | Notify `WIFI_AUTH_FAILED`，自动 `ROLLBACK → RECOVERING` 恢复旧网（`recovered=true`） | 4.4 真机 |
| 4 | Wi-Fi 正常但 Broker 不可达 | Notify `MQTT_CONNECT_TIMEOUT` / `MQTT_DNS_FAILED`，自动回滚恢复旧配置 | 4.4 真机 |
| 5 | 配网期间断电 | 原子 Blob + CRC32 保护，重启后仍为完整旧配置；Wi-Fi 驱动 NVS 无试连凭据 | 1.1 单测 + 4.4 |
| 6 | 配网进行中重复提交 | 返回 `PROV_BUSY`，不破坏当前事务 | 2.2 单测 + 4.4 |
| 7 | BLE 写入指令时 `s_cmd_queue` 已满 | GATT Write 返回 `BLE_ATT_ERR_INSUFFICIENT_RES`，不静默丢弃 | 3.1 + 4.1 |
| 8 | 命令执行期间手机 A 断开、手机 B 连上 | 命令安全执行，回执校验 `(conn_handle, conn_gen)` 不匹配后丢弃，绝不发给手机 B | 4.1 + 4.4 |
| 9 | 未配对认证设备写入配置 | GATT 层直接拒绝（`INSUFFICIENT_AUTHEN/ENC`） | 4.4 真机 |
| 10 | `REMOTE` 窗口内新设备发起配对 | 配对被拒绝；已绑定设备可重连 | 3.1 + 4.4 |
| 11 | 非 `PHYSICAL` 窗口 `force_save` / `net_reset` / `ble_unpair_all` | 拒绝 `PHYSICAL_WINDOW_REQUIRED` | 2.2 单测 + 4.1 + 4.4 |
| 12 | BLE 来源下发 `ota` / `rollback` / `factory_reset`，或 JSON 伪造 `source` | 拒绝 `ble_cmd_forbidden`；`source` 仅由入口决定 | 4.1 |
| 13 | ATT MTU 协商失败（维持 23B） | 按实际 MTU 降级摘要或明确报错，绝不静默截断 JSON | 2.1 + 3.1 |
| 14 | BLE `get_status` | `Ops Ack` 短回执 `more:true`，`Ops Result` Long Read 获得完整 JSON（不含 `wifi_pass`） | 4.1 + 4.4 |
| 15 | 试连期间离线缓存与下行命令 | `cache_pending` 不被 ack 删除、试连 Broker 下行命令被丢弃；提交后补传至已验证 Broker | 4.2 + 4.4 |
| 16 | `PENDING_VERIFY` / OTA 下载中 / 仿真断网时配网；配网中下发 `ota` | 分别返回 `OTA_PENDING_VERIFY` / `OTA_IN_PROGRESS` / `SIM_OFFLINE`；`ota` 返回 `prov_in_progress` | 2.2 单测 + 4.4 |
| 17 | 远程 MQTT `factory_reset` | 业务参数恢复默认，`gw_net` 与绑定保留，设备保持在线 | 1.1 单测 + 4.4 |
| 18 | BLE 广播停止后 Wi-Fi 故障失联 | 长按 PAGE 键 3s（不触发翻页）打开 `PHYSICAL` 窗口，LCD 显示一次性 Passkey 并成功重配 | 3.3 + 4.4 真机 |
| 19 | 开启 BLE 后多配置构建与压测 | `default` / `default + ble` / `default + prod` / `default + prod + ble` 均零新增警告，分区与 NVS 余量、内存/延迟符合预期 | 3.4 + 4.4 |
