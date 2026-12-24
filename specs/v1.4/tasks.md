# Implementation Plan: esp32-s3-edge-gateway v1.4 (NimBLE Secure Provisioning, GATT Telemetry/Ops & Coexistence Audit)

> **Status**: `Completed (Frozen)`
> **Design & Architecture Notes**: [design.md](design.md)
> **Predecessor**: [../v1.3/tasks.md](../v1.3/tasks.md)

## Goals & Traceability Index

- **G1 (Atomic `"gw_net"` NVS Config & Handshake Reconnect — `v1.4.0`)**: 在独立 NVS 命名空间 `"gw_net"` 以零隐式填充、带 `magic/version/crc32` 的原子 Blob `"net_cfg"` 存储网络凭据（`factory_reset` 默认保留、仅变更才提交、密码严格脱敏）；在 `net_mqtt` 启用 `WIFI_STORAGE_RAM`、试连期上行闸门、Wi-Fi/MQTT 显式切换握手与 `tx_id` MQTT 事件隔离（关联 `AGENTS.md` 不变量 #1, #3, #4）。
- **G2 (Host-Testable Protocol & Transaction Cores — `v1.4.1a`)**: 在接入 NimBLE 前先完成两个零 ESP-IDF/NimBLE 依赖的纯 C11 核心模块——`ble_prov_core`（复用 `cJSON` 严格解析与重复键拒绝、WPA 口令与 MQTT URI 校验、Notify 合并/优先限流与 MTU 选型）与 `prov_txn`（配网事务状态机、`tx_id`、前置互斥、窗口权限判定与统一错误码），全量接入宿主机 C 单测（关联不变量 #4, #6）。
- **G3 (NimBLE LE SC-Only Security, GATT Services & Physical Recovery — `v1.4.1b`)**: 基于 ESP-IDF 原生 NimBLE 实现低耦合 `ble_gateway` 组件（SC-Only、一次性 `esp_random()` LCD Passkey、`PHYSICAL`/`REMOTE` 窗口权限矩阵、Core 0 `ble_tx` 异步发送与 `(conn_handle, conn_gen)` 校验、`Ops Ack` 短回执 + `Ops Result` Long Read、满队返回 ATT 错误、启动内存门限与共存叠加层），并在 `gateway_ui` 落地 PAGE 键释放短按 / 长按 3s 维护窗口与 Passkey 覆盖层（关联不变量 #1, #5, #6）。
- **G4 (Decoupled Dual-Entry Control Plane & Coexistence Audit — `v1.4.2` / `v1.4.3`)**: 将控制面入口认证（MQTT HMAC vs BLE 会话授权）与业务执行解耦并落地 BLE 命令白名单与 OTA 反向互斥；接入 Core 0 配网 worker 与状态推送；扩展 `get_status` 完整内部内存/DMA/PSRAM 诊断指标，完成四套配置构建、7 场景共存性能矩阵与 19 项功能/异常验收（关联不变量 #1, #4, #5, #6）。

---

## Tasks

- [x] 1. 独立 `"gw_net"` 原子存储与 `net_mqtt` 切换握手/上行闸门 (`M1 / v1.4.0`: `G1`)
  - [x] 1.1 在 `edge_storage` 中实现独立命名空间 `"gw_net"` 的版本化原子 Blob `"net_cfg"` 及脱敏语义 ([design.md §2.5.1](design.md))
    - Meta: `Track: R | Redlines: #2, #3, #6 | Verify: full | Depends on: none`
    - Files: `components/edge_storage/include/edge_storage.h`, `components/edge_storage/edge_config.c`, `tests/host_c/test_host_runner.c` (sync: `ai-workflow/STATES.md`)
    - Spec:
      - 保持既有 `gateway_config_t` 与 `"gw_cfg"` ABI 零改动；新增嵌套 `gateway_mqtt_cfg_t` 的版本化结构体 `gateway_net_config_t`（`magic=0x47574E43`、`version=1`、`reserved`、`wifi_ssid[33]`、`wifi_pass[65]`、`mqtt`、`has_wifi`、`has_mqtt`、`pad[4]`、`crc32`），通过 `_Static_assert(offsetof(gateway_net_config_t, crc32) == 304)` 与 `_Static_assert(sizeof(gateway_net_config_t) == 308)` 编译期锁定零隐式填充，构造前整体 `memset(0)`。
      - 新增 `edge_net_config_load()` / `edge_net_config_save()` / `edge_net_config_reset()`，在独立 NVS 命名空间 `"gw_net"` 下以单键 `"net_cfg"` 原子 Blob 读写，仅当新旧 Blob 字节不同时执行 `nvs_set_blob()` + `nvs_commit()`（守住不变量 #3 与断电原子性）。
      - `edge_config_reset()`（MQTT `factory_reset`）仅擦除 `"gw_cfg"`，**保留 `"gw_net"`、`"gw_sys"/"boot_id"` 与 `"gw_sec"`**；所有 `ESP_LOG*` 与 `edge_syslog` 严禁输出 `wifi_pass` 明文。
      - 在 `tests/host_c/test_host_runner.c` 中补充 `"gw_net"` Blob 读写、损坏 `magic`/`version`/`crc32` 回退、无变更跳过提交、`edge_config_reset()` 保留 `"gw_net"` 及 `edge_net_config_reset()` 清空单测。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `idf.py build` 零新增警告

  - [x] 1.2 为 `net_mqtt` 启用 `WIFI_STORAGE_RAM`、试连上行闸门、显式切换握手与链路诊断，并在 `app_main` 接入回退加载 ([design.md §2.3.2–§2.3.4](design.md))
    - Meta: `Track: R | Redlines: #3, #4, #6 | Verify: full | Depends on: 1.1`
    - Files: `components/net_mqtt/include/net_mqtt.h`, `components/net_mqtt/net_mqtt.c`, `main/app_main.c` (sync: `ai-workflow/STATES.md`)
    - Spec:
      - `net_mqtt_start()` 在 `esp_wifi_init()` 之后显式调用 `esp_wifi_set_storage(WIFI_STORAGE_RAM)`，确保 Wi-Fi 驱动绝不将试连凭据写入 `nvs.net80211`（`"gw_net"` 为唯一持久化可信源）。
      - 新增上行闸门 `net_mqtt_set_uplink_gate(bool open)`：关闭期间 `net_mqtt_is_connected()` / `net_mqtt_has_broker_ack()` 对业务返回 `false`（遥测与补传按离线路径安全写 Flash 缓存，零 PUBACK、零 `edge_cache_ack()`），且 `MQTT_EVENT_DATA` 丢弃下行指令；SUBSCRIBE/SUBACK 正常执行供试连成功判据使用。
      - 新增 `net_mqtt_reconfigure(const char *ssid, const char *password, const char *broker_uri, const char *client_id, uint32_t tx_id)` 与 `net_mqtt_get_link_diag()`：严格按「置位 `s_switching` 抑制自动重连 → 同步 `stop+destroy` 旧 MQTT 客户端 → `esp_wifi_disconnect()` 等待主动断开消费（`<= 500ms` 分片喂 TWDT）→ `s_net_cfg_mutex` 更新配置快照并 `esp_wifi_set_config()` → 清 `s_switching` 发起连接 → `GOT_IP` 后以 `handler_args=(void*)(uintptr_t)tx_id` 创建新 MQTT 客户端并丢弃 `handler_args != s_tx_id` 旧事件」执行；实现 Wi-Fi 断连 reason 与 MQTT 错误到标准错误码（§2.3.4）的映射；日志严禁输出密码明文。
      - 在 `main/app_main.c` 启动时优先调用 `edge_net_config_load()`，无有效 `"gw_net"` 配置时无缝回退编译默认值，保持 Wokwi 开箱即用行为零变化。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `idf.py build` 零新增警告
    - Hardware/Sim Gate: 在 1.3 Checkpoint 验证 Wokwi 仿真下默认无 `"gw_net"` 配置时自动回退 `Wokwi-GUEST` 与 `broker.emqx.io` 正常联网上报

  - [x] 1.3 Checkpoint — M1 动态网络配置与切换握手回归收口
    - Meta: `Track: N | Redlines: none | Verify: full | Depends on: 1.1, 1.2`
    - Files: none
    - Spec:
      - 执行全量宿主机 C/Python 单测与 `idf.py build`，并在 Wokwi 核对冷启动默认回退联网、`factory_reset` 保持在线与断网续传零回归。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `idf.py build` 零新增警告
    - Hardware/Sim Gate: Wokwi 仿真验证冷启动自动回退联网、`get_status` 正常、远程 `factory_reset` 后不断网及断网续传零回归

- [x] 2. 纯 C11 协议核心 (`ble_prov_core`) 与配网事务状态机 (`prov_txn`) 宿主机单测先行 (`M2 / v1.4.1a`: `G2`)
  - [x] 2.1 实现纯 C11 `ble_prov_core`（复用 `cJSON` 严格解析、WPA/URI 校验与 Notify 合并限流/MTU 选型）([design.md §2.1, §2.4.1, §2.5.2, §2.5.3, §2.6.3](design.md))
    - Meta: `Track: R | Redlines: #5, #6 | Verify: full | Depends on: 1.3`
    - Files: `components/ble_gateway/include/ble_prov_core.h`, `components/ble_gateway/ble_prov_core.c`, `tests/host_c/test_host_runner.c`, `tests/test_c_host_suite.py`
    - Spec:
      - 实现零 NimBLE 依赖的纯 C11 协议模块 `ble_prov_core`（仅负责 JSON/URI 解析校验、Notify 合并限流与 MTU 选型，不持有事务状态或 `tx_id`）：
        - 复用 ESP-IDF 自带 `cJSON` 解析配网 JSON（严禁手写 `strstr`/`sscanf`），遍历 `child` 链表显式拒绝重复键、未知键、非法嵌套类型与非布尔 `force_save`；
        - 按 WPA 规则校验 `ssid`（UTF-8 字节长度 1..32B，拒控制字符）与 `pass`（空串、8..63 可打印 ASCII 或 64 位 hex，否则 `INVALID_PASSWORD`）；
        - 严格校验 MQTT URI（合法 scheme `mqtt://`/`mqtts://`/`ws://`/`wss://`、host 非空、可选 port `1..65535`、总长 `< 128B`、无空白/控制字符，支持 TLS-only 策略开关）；
        - 实现设备状态 Notify 合并限流器（周期遥测最新值覆写 + `min_interval_ms` 限流；关键状态变化高优先级穿透；队列满时周期丢旧保新、关键事件保留并计数）及基于实际 `eff_mtu = att_mtu - 3` 的完整 JSON（`<= 240B`）/ 低 MTU（23B）防截断降级摘要选择。
      - 在 `tests/test_c_host_suite.py` 中从 `$IDF_PATH/components/json/cJSON` 编入 `cJSON.c` 与 `ble_prov_core.c`（`IDF_PATH` 缺失时明确失败），在 `tests/host_c/test_host_runner.c` 补齐重复键、转义引号、超长 UTF-8、WPA 口令边界、非法 URI、低 MTU（23B）防护与限流穿透全量单测，`-std=c11 -Wall -Wextra -Werror` 零警告。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿

  - [x] 2.2 实现纯 C11 `prov_txn` 配网事务状态机、前置互斥、窗口权限判定与统一错误码表 ([design.md §2.1, §2.2.2, §2.3](design.md))
    - Meta: `Track: R | Redlines: #5, #6 | Verify: full | Depends on: 2.1`
    - Files: `main/prov_txn.h`, `main/prov_txn.c`, `tests/host_c/test_host_runner.c`, `tests/test_c_host_suite.py`
    - Spec:
      - 实现零 ESP-IDF/NimBLE 依赖的纯 C11 事务状态机模块 `prov_txn`：
        - 覆盖完整状态机 `IDLE → VALIDATING → TRIAL_CONNECTING → MQTT_VERIFIED → COMMIT` / `FORCE_COMMIT` / `ROLLBACK → RECOVERING → IDLE`，维护单调 `tx_id` 与旧配置快照；
        - 集中判定所有前置互斥（`PROV_BUSY`、`OTA_PENDING_VERIFY`、`OTA_IN_PROGRESS`、`SIM_OFFLINE`）与窗口权限（无窗口拒绝 `WINDOW_REQUIRED`、`force_save:true` 非 `PHYSICAL` 窗口拒绝 `PHYSICAL_WINDOW_REQUIRED`）；
        - 严格对齐 [design.md §2.3.4](design.md) 唯一错误码表与成功态（`APPLIED` / `SAVED_UNVERIFIED`），提供 `Prov Status` Notify JSON 序列化（支持低 MTU 保护）。
      - 将 `main/prov_txn.c` 纳入 `tests/test_c_host_suite.py` 与 `tests/host_c/test_host_runner.c`，覆盖前置互斥拒绝、并发重入 `PROV_BUSY`、非物理窗 `force_save` 拒绝、试连成功提交、试连失败 `ROLLBACK → RECOVERING`（含恢复成功与恢复超时）及 `NVS_COMMIT_FAILED` 回滚全路径单测，`-std=c11 -Wall -Wextra -Werror` 零警告。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿

  - [x] 2.3 Checkpoint — M2 纯 C11 协议与事务状态机宿主机单测收口
    - Meta: `Track: N | Redlines: none | Verify: full | Depends on: 2.1, 2.2`
    - Files: none
    - Spec:
      - 复核全量宿主机 C/Python 单测绿灯与 `-Wall -Wextra -Werror` 零警告，冻结 `ble_prov_core` 与 `prov_txn` 头文件契约后再进入 NimBLE 传输层开发。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿

- [x] 3. NimBLE LE SC-Only 安全传输、双 GATT 服务、物理恢复窗口与多配置构建 (`M3 / v1.4.1b`: `G3`, `G4`)
  - [x] 3.1 实现 `components/ble_gateway` NimBLE 安全传输层、双 GATT 服务、`ble_tx` 异步任务与禁用桩 ([design.md §2.2, §2.4, §2.6.2](design.md))
    - Meta: `Track: R | Redlines: #3, #5, #6 | Verify: full | Depends on: 2.3`
    - Files: `components/ble_gateway/CMakeLists.txt`, `components/ble_gateway/include/ble_gateway.h`, `components/ble_gateway/ble_gatt_svr.c`, `components/ble_gateway/ble_gateway.c`
    - Spec:
      - 实现独立组件 `ble_gateway`（仅依赖 `bt`、`json`、`freertos`、`esp_timer` 等系统组件，严禁依赖 `net_mqtt`/`edge_storage`/`gateway_ui`/`main/`）；通过回调注入 `prov_submit_cb`、`ops_cmd_cb`、`passkey_display_cb`。
      - 落地 LE SC-Only 安全模型：`IO_CAP = DISPLAY_ONLY`，拒绝 Legacy Pairing 与 Just Works；配对时用 `esp_random()` 生成 6 位一次性 Passkey 并通过 `passkey_display_cb` 展示，配对结束或窗口关闭即清除；仅 `PHYSICAL` 窗口内允许新配对，`REMOTE` 窗口拒绝新配对仅允许已绑定设备重连；支持 `ble_gateway_open_window(type, timeout_s)`（`REMOTE` 可升级 `PHYSICAL`，反之不可）与 `ble_gateway_unpair_all()`；启动前检查 `heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) >= CONFIG_GATEWAY_BLE_MIN_INTERNAL_BLOCK_KB`，不足则跳过 BLE 不 abort。
      - 注册 Provisioning Service（`Prov Write` `WRITE_ENC|WRITE_AUTHEN`、`Prov Status` `READ_ENC|READ_AUTHEN|NOTIFY`）与 Telemetry/Ops Service（`Device Status` `READ_ENC|READ_AUTHEN|NOTIFY`、`Ops Command` `WRITE_ENC|WRITE_AUTHEN`、`Ops Ack` `NOTIFY` 短回执、`Ops Result` `READ_ENC|READ_AUTHEN` Long Read 缓存 `<= 1KB`）：
        - 连接后主动发起 MTU Exchange（目标 247B），发 Notify 前按实测 `ble_att_mtu - 3` 保护不静默截断，支持 Long Write/Long Read；
        - 维护连接代次 `conn_gen` 与 Core 0 专用 `ble_tx` 任务（`<= 500ms` 分片喂 TWDT 20s）消费有界 TX 队列，校验 `(conn_handle, conn_gen)` 及 CCCD 后调用 `ble_gatts_notify_custom()`，提供 Notify TX 完成同步等待供 BLE `reboot` 使用；
        - GATT Write 回调非阻塞，入队满时立即返回 `BLE_ATT_ERR_INSUFFICIENT_RES`（绝不返回 `0`）。
      - 当 `CONFIG_GATEWAY_BLE_ENABLE=n` 时编译为零开销桩函数，确保默认 Wokwi 配置零额外开销。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `idf.py build` 零新增警告

  - [x] 3.2 新增 BLE Kconfig 菜单、`sdkconfig.defaults.ble` 共存叠加层并更新 `main/CMakeLists.txt` ([design.md §2.1, §2.6.2, §3](design.md))
    - Meta: `Track: R | Redlines: #5, #6 | Verify: full | Depends on: 3.1`
    - Files: `main/Kconfig.projbuild`, `sdkconfig.defaults.ble`, `main/CMakeLists.txt` (sync: `ai-workflow/STATES.md`)
    - Spec:
      - 在 `main/Kconfig.projbuild` 新增 `BLE Provisioning & GATT Service Configuration` 子菜单：`CONFIG_GATEWAY_BLE_ENABLE`（默认 `n`，`depends on GATEWAY_UI_ENABLE`）、`CONFIG_GATEWAY_BLE_DEVICE_NAME`（默认 `"ESP32S3-EdgeGW"`）、`CONFIG_GATEWAY_BLE_ADV_TIMEOUT_S`（默认 `300`）、`CONFIG_GATEWAY_BLE_NOTIFY_MIN_MS`（默认 `1000`）、`CONFIG_GATEWAY_BLE_MIN_INTERNAL_BLOCK_KB`、`CONFIG_GATEWAY_PROV_TRIAL_TIMEOUT_S`、`CONFIG_GATEWAY_PROV_RECOVER_TIMEOUT_S`；**严禁提供静态 Passkey Kconfig 项**。
      - 新增 `sdkconfig.defaults.ble` 叠加层：启用 `CONFIG_BT_ENABLED=y`、`CONFIG_BT_NIMBLE_ENABLED=y`、`CONFIG_BT_NIMBLE_PINNED_TO_CORE_0=y`、`CONFIG_BT_CTRL_PINNED_TO_CORE_0=y`、`CONFIG_BT_NIMBLE_MAX_CONNECTIONS=1`、`CONFIG_BT_NIMBLE_SECURITY_ENABLE=y`、`CONFIG_BT_NIMBLE_NVS_PERSIST=y`、`CONFIG_BT_NIMBLE_MAX_BONDS=2`、`CONFIG_ESP_COEX_SW_COEXIST_ENABLE=y`、`CONFIG_GATEWAY_BLE_ENABLE=y`（保持 `CONFIG_SPIRAM_IGNORE_NOTFOUND=y`，守住不变量 #1, #6）。
      - 在 `main/CMakeLists.txt` 注册 `prov_txn.c` 与 `REQUIRES ble_gateway`，并在 `ai-workflow/STATES.md` 同步登记 `ble_gateway` 与 `prov_txn` 契约。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `default` 与 `default + ble` `idf.py build` 均零新增警告

  - [x] 3.3 改造 `gateway_ui` 支持 PAGE 键释放短按 / 长按 3s 维护窗口与 Passkey 覆盖层显示 ([design.md §2.2.1, §2.6.1](design.md))
    - Meta: `Track: R | Redlines: #1, #6 | Verify: full | Depends on: 3.2`
    - Files: `components/gateway_ui/include/gateway_ui.h`, `components/gateway_ui/priv_include/ui_internal.h`, `components/gateway_ui/ui_bsp.c`, `components/gateway_ui/gateway_ui.c`, `components/gateway_ui/ui_screen_main.c` (sync: `ai-workflow/STATES.md`)
    - Spec:
      - 将 PAGE 键中断改为 `GPIO_INTR_ANYEDGE`（不改 `diagram.json` 引脚映射，NET/UP/DOWN 语义不变），在 Core 1 `ui_ctrl_task` 既有 100ms 节拍中检测电平：按住 `< 3s` 松开执行原有短按翻页/唤醒语义；按住满 `3s` 立即触发一次维护窗口回调（非阻塞投递给外部，松开不再翻页）。
      - 新增解耦回调注册 `gateway_ui_set_maint_window_cb()` 及 Passkey 覆盖层接口 `gateway_ui_show_passkey(uint32_t passkey)` / `gateway_ui_clear_passkey()`（显示时自动调用 `gateway_ui_wake()` 唤醒息屏，遵循现有 `lvgl_port_lock -> s_state_mutex` 锁顺序且零 Flash 锁嵌套）。
      - 同步更新 `ai-workflow/STATES.md` 中 `gateway_ui` 的按键交互与覆盖层状态契约。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `default` 与 `default + ble` `idf.py build` 均零新增警告
    - Hardware/Sim Gate: 在 3.4 Checkpoint / Wokwi 验证短按松手翻页、长按 3s 不翻页并触发维护回调

  - [x] 3.4 Checkpoint — M3 四配置构建、PSRAM 卸载评估与 Flash/NVS 余量审计
    - Meta: `Track: N | Redlines: none | Verify: full | Depends on: 3.1, 3.2, 3.3`
    - Files: none
    - Spec:
      - 依次验证 `default`（Wokwi）、`default + ble`、`default + prod`、`default + prod + ble` 四套配置构建均零新增警告，核对 `ota_0`（`2.5 MB`）分区余量与静态 DRAM/IRAM 增量。
      - 评估 `CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_EXTERNAL` 与 `CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP` 对内部 SRAM 的收益（保持 PSRAM 缺失自动回退），并准备以 `nvs_get_stats()` 审计 `0x6000` NVS 分区在写入 NimBLE 绑定与 `"gw_net"` 前后的条目余量。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `default` / `default + ble` / `default + prod` `idf.py build` 均零新增警告且固件体积满足 `2.5 MB` 槽位余量

- [x] 4. 控制面认证解耦与白名单、Core 0 配网 Worker 集成与共存验收 (`M4 / v1.4.2 + v1.4.3`: `G1`, `G3`, `G4`)
  - [x] 4.1 扩展 `cmd_handler` 实现认证解耦、BLE 命令白名单、`Ops Ack/Result` 分离与完整内存指标 ([design.md §2.2.3, §2.4.2, §2.4.3, §2.6.4](design.md))
    - Meta: `Track: R | Redlines: #1, #3, #6 | Verify: full | Depends on: 3.4`
    - Files: `main/cmd_handler.h`, `main/cmd_handler.c`, `tests/test_cmd_auth.py` (sync: `ai-workflow/STATES.md`)
    - Spec:
      - 扩展 `cmd_message_t` 携带 `source`（`CMD_SRC_MQTT` / `CMD_SRC_BLE`，**仅由入口函数写入、严禁从 JSON 解析**）、`conn_handle`、`conn_gen`、`window_type`、`payload_len`；新增返回 `esp_err_t` 的非阻塞入口 `cmd_handler_on_ble_cmd()`（队满返回 `ESP_ERR_NO_MEM` 供 GATT 返回 `BLE_ATT_ERR_INSUFFICIENT_RES`）。
      - 认证解耦与白名单：MQTT 入口走 `cmd_auth_verify()`；BLE 入口跳过 MQTT HMAC 并严格执行 §2.2.3 白名单——允许 `get_status`/`set_interval`/`set_relay`/`reboot` 及 `ble_adv(enable:false)`，`net_reset`/`ble_unpair_all` 仅 `PHYSICAL` 窗口放行（否则 `PHYSICAL_WINDOW_REQUIRED`），拒绝 `ota`/`rollback`/`factory_reset`（`ble_cmd_forbidden`）；配网事务非 `IDLE` 时拒绝 MQTT `ota`/`rollback`（`prov_in_progress`）。
      - BLE 回执通过回调投递至 `ble_gateway` 异步 TX 队列（严禁 `cmd_task` 直调 NimBLE API）：短回执发 `Ops Ack` Notify（长结果如 `get_status` 置 `more:true` 并写入 `Ops Result` Long Read 缓存 `<= 1KB`，不含 `wifi_pass`）；BLE 来源 `reboot` 等待 `BLE_GAP_EVENT_NOTIFY_TX` 或超时后再重启。
      - `get_status` 向后兼容新增 `internal_free_heap`、`internal_min_free_heap`、`internal_largest_block`、`internal_dma_free_heap`、`psram_free_heap`、`ble_enabled`、`ble_connected`、`ble_advertising`、`ble_window`、`prov_state`；MQTT 新增 `ble_adv` 开关 `REMOTE` 窗口；在 `tests/test_cmd_auth.py` 补充不破坏既有断言的白名单与来源防伪造用例。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `default` 与 `default + ble` `idf.py build` 均零新增警告

  - [x] 4.2 实现 Core 0 配网 Worker (`prov_worker`) 并在 `app_main` 编排两阶段事务、物理窗口与 Passkey 接线 ([design.md §2.1, §2.2.2, §2.3](design.md))
    - Meta: `Track: R | Redlines: #1, #3, #4, #6 | Verify: full | Depends on: 4.1`
    - Files: `main/prov_worker.h`, `main/prov_worker.c`, `main/app_main.c`, `main/CMakeLists.txt` (sync: `ai-workflow/STATES.md`)
    - Spec:
      - 新增独立模块 `main/prov_worker.{h,c}` 运行于 Core 0（`<= 500ms` 分片等待并喂 TWDT 20s）：独占驱动 `prov_txn` 状态机，完整执行「关上行闸门 `net_mqtt_set_uplink_gate(false)` → `net_mqtt_reconfigure(cfg, tx_id)` → 监测 `tx_id` 匹配的 `GOT_IP && MQTT_CONNECTED && SUBACK` → 原子写 `edge_net_config_save()` → 开闸门并 Notify `APPLIED`；失败则 `ROLLBACK → RECOVERING` 恢复旧配置快照重连旧网并开闸门 Notify `FAILED(err, recovered)`」；支持 `PHYSICAL` 窗口下的 `force_save`（Notify `SAVED_UNVERIFIED`）与 `net_reset`。
      - 在 `main/app_main.c` 完成全链路编排：BLE 构建且 `"gw_net"` 无有效配置时首次启动自动打开 `PHYSICAL` 窗口；Core 1 `gateway_ui` 长按 3s 回调经非阻塞队列投递至 Core 0 打开/升级 `PHYSICAL` 窗口；`passkey_display_cb` 转发至 `gateway_ui_show_passkey()` / `clear_passkey()`；双向接线 `ble_gateway` ↔ `cmd_handler` 与 `prov_worker` OTA 互斥查询；接入 `prov_worker` 栈高水位监控。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `default` 与 `default + ble` `idf.py build` 均零新增警告

  - [x] 4.3 在 `telemetry_service` 接入 Core 0 状态快照推送并核对 `ota_self_test` 非阻塞边界 ([design.md §2.1, §2.6.3](design.md))
    - Meta: `Track: R | Redlines: #1, #6 | Verify: full | Depends on: 4.2`
    - Files: `main/telemetry_service.h`, `main/telemetry_service.c`, `main/app_main.c` (sync: `ai-workflow/STATES.md`)
    - Spec:
      - 在 `main/telemetry_service.c` 的 Core 0 路径周期性将最新采样、网络态、`cache_pending`、OTA 状态与内部空闲 SRAM 推送至 `ble_gateway_update_status()`（非阻塞，严禁阻塞 Core 1 `sensor_poll_task`），并在关键状态跃迁（Wi-Fi/MQTT 断连、继电器切换、OTA 状态变更）触发高优先级状态通知。
      - 保持 `ota_self_test` 不受 BLE 连接状态阻塞（守住不变量 #5），同时确保试连期间关闭上行闸门不会误放行离线缓存回放。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `default` 与 `default + ble` `idf.py build` 均零新增警告
    - Hardware/Sim Gate: 在 4.4 Checkpoint 完成 Wokwi 默认配置回归与 ESP32-S3 真机全量验收

  - [x] 4.4 Checkpoint — `v1.4` 全量回归、7 场景共存性能审计与 19 项验收场景收口 (`v1.4.3`)
    - Meta: `Track: N | Redlines: none | Verify: full | Depends on: 4.1, 4.2, 4.3`
    - Files: none
    - Spec:
      - 执行全量宿主机 C/Python 单测与 `default` / `default + ble` / `default + prod` / `default + prod + ble` 四套配置构建，核对零新增警告、Flash 分区余量、`nvs_get_stats()` NVS 余量与 PSRAM 缺失降级配置。
      - 基于真机实测校准 `CONFIG_GATEWAY_BLE_MIN_INTERNAL_BLOCK_KB`、`CONFIG_GATEWAY_PROV_TRIAL_TIMEOUT_S`、`CONFIG_GATEWAY_PROV_RECOVER_TIMEOUT_S` 默认值，汇总 [design.md §4.1](design.md) 7 场景共存性能审计数据（MQTT P50/P95/P99、Internal Free/Min/Largest/DMA Heap、任务 `stack_hwm` 与 Core 1 采样抖动），冻结 `v1.4` 里程碑并同步更新 `README.md`。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `default` / `default + ble` / `default + prod` `idf.py build` 均零新增警告
    - Hardware/Sim Gate:
      - **Wokwi 仿真（`default` 配置）**：验证默认启动零回归、PAGE 短按释放翻页、`get_status` 新增内存/BLE 字段、`tools/wokwi_stress_bench.py --mode quick` 零丢包；
      - **ESP32-S3 真机 + ILI9341 + 手机 nRF Connect（`default + ble` 配置）**：逐项验证 [design.md §4.1–§4.2](design.md) 的 7 场景共存性能矩阵与全部 19 项验收场景（SC-Only 一次性 LCD Passkey 配对、`REMOTE` 窗口拒新配对、BLE 命令白名单、试连期上行闸门保护缓存不被误删、错误密码/不可达 Broker 回滚恢复旧网、`Ops Ack` 短回执 + `Ops Result` Long Read、低 MTU 防截断、队满返回 ATT 错误、断连重连不串包、长按 PAGE 键 3s 无翻页拉起 `PHYSICAL` 窗口、共存压测零 TWDT 复位）。
