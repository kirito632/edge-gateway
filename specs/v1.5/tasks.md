# Implementation Plan: esp32-s3-edge-gateway v1.5 (Storage & Control-Plane Hardening, MQTT Auth, PSRAM/Crash Observability & Doc Alignment)

> **Status**: `Active`
> **Design & Architecture Notes**: [design.md](design.md)
> **Predecessor**: [../v1.4/tasks.md](../v1.4/tasks.md)

## Goals & Traceability Index

- **G1 (Storage Consistency, Wrap-Around Safety & Self-Contained Four-Config CI — `v1.5.0`)**: 根治 `edge_storage` v3 坏槽作废魔数错配引发的 `edge_cache_ack_n()` 双重扣减 `pending_cnt` 缺陷，实现坏首槽不丢扇区强制细扫、中间扇区尾槽探测与带下溢保护的 `cache`/`syslog` 32 位 `seq_id` 模回绕比较；内置兜底 `cJSON` 解除宿主机 C 单测对外部 `IDF_PATH` 的硬耦合，并将 GitHub Actions CI 升级为自包含单测 + `-D SDKCONFIG` 隔离四配置构建与 `2.5MB` 分区余量门禁（关联 `AGENTS.md` 不变量 #2, #5, #6）。
- **G2 (Control-Plane Race Fixes, Reboot-Safe Replay Protection & MQTT Credentials — `v1.5.1`)**: 消除 BLE `Ops Ack` `NOTIFY_TX` 全路径序号串扰/早退死等、配网期 `net_reset` 假成功及试连期 `sim_offline` 未回滚 RAM 配置隐患；将真实 `main/cmd_auth.c` 编入宿主机 C 单测并补齐入口全树重复 JSON 键拒绝与 SNTP 未对时下的持久化 `boot_id` 签名绑定防跨重启重放；在严守 BLE ATT `512B` 属性上限下，以向后兼容 `v1` 的 `"gw_net"` 原子 Blob `v2`（`436B`）扩展私有 MQTT Broker `username`/`password` 认证与全链路脱敏（关联不变量 #1, #3, #4）。
- **G3 (Graceful PSRAM Offloading, Coredump Crash Summary & Hardware/UI Observability — `v1.5.2`)**: 在严格保持 `CONFIG_SPIRAM_IGNORE_NOTFOUND=y` 无 PSRAM 自动回退的前提下启用 Wi-Fi/lwIP 与 mbedTLS 的 Octal PSRAM 分流并加固 NimBLE Host 栈余量；接入 `espcoredump` 堆分配提取崩溃摘要写入 `syslog` 与 `get_status`；收敛 Modbus RS485 遵循离线退避且防 NVS 误覆写的上电继电器同步、`0x06` 异常帧 3B 头快返与 `10ms` 帧间间隔；扩容 `160B` 在线发送缓冲支持可选 `epoch` 字段，并为 `ui_ctrl_task` 接入 TWDT 与 `< 250ms` 跃迁响应的顶栏无遮挡 BLE 状态副角标（关联不变量 #1, #5, #6）。
- **G4 (Architecture Documentation & Workflow Index Alignment — `v1.5.3`)**: 将 `README.md`、`docs/` 三篇架构与存储深度解析文档及 `ai-workflow/MEMORY.md` 全面对齐至 `v1.5` 双核任务拓扑、拆分锁域与四命名空间 NVS 现状，消除历史版本文档漂移（关联不变量 #1–#6）。

---

## Tasks

- [x] 1. 存储一致性修复、32 位序号模回绕与自包含四配置 CI (`M1 / v1.5.0`: `G1`)
  - [x] 1.1 修复 `edge_storage` v3 坏槽作废魔数错配、坏首槽保留细扫/尾槽探测与 32 位 `seq_id` 模回绕比较 ([design.md §2.1](design.md))
    - Meta: `Track: R | Redlines: #2, #6 | Verify: full | Depends on: none`
    - Files: `components/edge_storage/priv_include/storage_internal.h`, `components/edge_storage/edge_cache_v3_codec.c`, `components/edge_storage/edge_storage.c`, `components/edge_storage/edge_syslog.c`, `tests/host_c/test_host_runner.c` (sync: `ai-workflow/STATES.md`)
    - Spec:
      - 修复 `invalidate_corrupt_cache_slot()`：按当前槽格式分别写入 `CACHE_V3_MAGIC_SENT` (`0x5A5AA5B0`) 或 `CACHE_MAGIC_SENT` (`0x5A5AA500`)（均遵守 NOR `1 -> 0` 位清零）；在 `edge_cache_ack_n()` 中使用 `edge_cache_is_magic_sent(magic)` 识别双版本已删除槽位，仅推进 `s_cache_read_off` 而不重复扣减 `s_cache_pending_cnt`。
      - 增强 `scan_cache_partition()`：Pass 1 仅对 `VALID` 首槽校验 CRC32（`SENT` 首槽不验槽体 CRC），若 `VALID` 首槽 `magic`/`seq_id` 合法但 CRC 失败，**保留 `sec_seq[s]` 不跳过扇区**并标记 `sec_force_fine[s] = true`；Pass 2 对中间 `VALID` 头扇区探测末槽，仅在 `!sec_force_fine[s]` 且首末槽均为有效 `VALID`、模回绕序号差匹配满扇区槽数时按 O(1) 满算，否则执行 `fine_scan_cache_sector()` 精确恢复 `valid_cnt` 与 `min_valid_off`（首槽损坏时 `read_off` 取首个有效槽偏移或顺延下一有效扇区）。
      - 在 `edge_cache_v3_codec.c` 实现带 `0` / `0xFFFFFFFFU` 前置下溢拦截的 `[1, 0xFFFFFFFE]` 模半环比较 `edge_seq_is_newer(a, b)` 与差值辅助函数，统一替换 `edge_storage.c` 与 `edge_syslog.c` 冷启动扫描及日志倒序读取中的无符号裸 `>` / `<` 比较。
      - 在 `tests/host_c/test_host_runner.c` 新增「v3 批次夹杂 CRC 坏槽 `peek_batch + ack_n` 计数守恒」「`VALID`/`SENT` 首槽 CRC 损坏不丢同扇区后续有效记录」「中间扇区半写跳槽精确计数」与「`cache`/`syslog` 跨 `0xFFFFFFFE -> 1` 回绕恢复与倒序读取」C 单测。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `idf.py build` 零新增警告

  - [x] 1.2 内置兜底 `cJSON` 解除宿主机 C 单测外部 `IDF_PATH` 硬耦合，并升级 GitHub Actions 四配置隔离 CI 门禁 ([design.md §2.2](design.md))
    - Meta: `Track: R | Redlines: #5 | Verify: smoke | Depends on: 1.1`
    - Files: `tests/host_c/vendor/cJSON/cJSON.h`, `tests/host_c/vendor/cJSON/cJSON.c`, `tests/test_c_host_suite.py`, `.github/workflows/ci.yml`
    - Spec:
      - 在 `tests/host_c/vendor/cJSON/` 放入与 ESP-IDF v5.4 同版本的 MIT `cJSON.{c,h}`（仅用于宿主机单测，不纳入 ESP-IDF 组件构建）；更新 `tests/test_c_host_suite.py` 为“当 `IDF_PATH` 已配置且 `$IDF_PATH/components/json/cJSON/cJSON.c` 实际可读时优先使用 IDF 源码，否则自动回退至内置 `vendor/cJSON`”，确保无 `IDF_PATH` 或受限沙箱下 `python -m unittest discover -s tests -v` 零外部依赖全绿。
      - 更新 `.github/workflows/ci.yml`：`host-tests` 直接离线运行全量 Python + C 单测；`firmware-build` 以独立 `-B <dir> -D SDKCONFIG=<dir>/sdkconfig` 隔离构建 `default`、`default + ble`、`default + prod`、`default + prod + ble` 四套配置（杜绝根目录 `./sdkconfig` 串染），输出 `idf.py size` 并校验各配置 `.bin` 体积小于 `ota_0` 分区上限 `0x280000`（`2.5 MB`）。
    - Offline Gate: 未设置 `IDF_PATH` 下 `python -m unittest discover -s tests -v` 全绿

  - [x] 1.3 Checkpoint — M1 存储一致性与自包含四配置 CI 门禁收口
    - Meta: `Track: N | Redlines: none | Verify: full | Depends on: 1.1, 1.2`
    - Files: none
    - Spec:
      - 在无 `IDF_PATH` 与激活 ESP-IDF 两种环境下分别核验全量宿主机单测绿灯，并本地执行四套隔离配置 `idf.py build` 验证零新增警告与分区余量。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + 四配置 `idf.py build` 零新增警告

- [x] 2. 控制面竞态消除、未对时 `boot_id` 防重放与私有 MQTT 认证 (`M2 / v1.5.1`: `G2`)
  - [x] 2.1 修复 BLE `Ops Ack` `NOTIFY_TX` 全路径序号匹配、配网期 `net_reset` 互斥与试连期 `sim_offline` 回滚快退 ([design.md §2.3.1, §2.3.2](design.md))
    - Meta: `Track: R | Redlines: #1, #5, #6 | Verify: full | Depends on: 1.3`
    - Files: `components/ble_gateway/ble_gateway.c`, `main/cmd_handler.c`, `main/prov_worker.c`, `tests/test_cmd_auth.py` (sync: `ai-workflow/STATES.md`)
    - Spec:
      - 在 `ble_gateway.c` 为 `Ops Ack` 引入单调 32 位 `ack_seq`：仅在 `xQueueSend == pdTRUE` 成功后提交目标等待序号；在 `BLE_GAP_EVENT_NOTIFY_TX`、未连接/未订阅跳过、`send_notify_mtu_safe()` 全部早退分支（`eff == 0`、降级格式化失败、`mbuf` OOM、`notify_custom != 0`）推进完成序号并释放 `s_notify_tx_sem`；在 `DISCONNECT` 与 `ble_on_reset` 中直接将完成序号对齐至最新目标序号，使 `ble_gateway_wait_notify_tx()` 既不被前序 ACK 提前唤醒也不因异常早退死等。
      - 在 `cmd_handler.c` 处理 BLE `net_reset` 前检查 `is_prov_active()`，配网非 `IDLE` 时立即返回 `{"ok":false,"err":"prov_in_progress"}`；在 `tests/test_cmd_auth.py` 补充配网期 `net_reset` 拦截用例。
      - 在 `prov_worker.c` 的 `TRIAL_CONNECTING` 轮询中检测到 `net_mqtt_is_sim_offline()` 时，设 `PROV_ERR_SIM_OFFLINE` 转入 `ROLLBACK -> RECOVERING` 调用一次 `net_mqtt_reconfigure` **将 RAM Wi-Fi/MQTT 配置还原为 `old_cfg`**，随后在 `RECOVERING` 检测到 `sim_offline` 时立即以 `recovered=false` 结束等待并打开上行闸门，防止恢复联网后直连未验证新 Broker。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `default` 与 `default + ble` `idf.py build` 零新增警告

  - [x] 2.2 补齐宿主机 `mbedtls/md.h` HMAC-SHA256 与 `nvs_get_str` 桩并将真实 `main/cmd_auth.c` 编入 C 单测套件 ([design.md §2.3.3](design.md))
    - Meta: `Track: R | Redlines: #5 | Verify: smoke | Depends on: 2.1`
    - Files: `tests/host_c/esp_idf_shim.h`, `tests/host_c/esp_idf_shim.c`, `tests/test_c_host_suite.py`, `tests/host_c/test_host_runner.c`
    - Spec:
      - 在 `tests/test_c_host_suite.py` 的 `SHIM_FORWARD_HEADERS` 新增 `"mbedtls/md.h"` 并编入 `main/cmd_auth.c`。
      - 在 `tests/host_c/esp_idf_shim.{h,c}` 实现 `nvs_get_str()`/`nvs_set_str()` 桩及标准 SHA-256 + RFC 2104 HMAC-SHA256 的 `mbedtls_md_info_from_type()` / `mbedtls_md_hmac()` 桩；在 `test_host_runner.c` 建立真实 `cmd_auth.c` 的基线验签、大小写十六进制、16 槽 `nonce` 防重放与篡改不污染缓存 C 单测。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿

  - [x] 2.3 加固 `cmd_auth` 入口全树重复 JSON 键拒绝与未对时 `boot_id` 签名绑定防跨重启重放 ([design.md §2.3.3](design.md))
    - Meta: `Track: R | Redlines: #1, #3, #5 | Verify: full | Depends on: 2.2`
    - Files: `main/cmd_auth.c`, `tests/host_c/test_host_runner.c`, `tests/test_cmd_auth.py` (sync: `ai-workflow/STATES.md`)
    - Spec:
      - 在 `main/cmd_auth.c` 的 `cmd_auth_verify()` **最入口**（早于 `DEV_BYPASS` 与 `"sig"` 提取）递归检测整个 `root` 的同层重复键，命中任一重复键（含双 `"sig"` 或无签名包重复键）立即设 `*err_out = "invalid_json"` 并返回 `false`。
      - 引入 `"edge_storage.h"` 读取 `edge_storage_get_boot_id()`：当 `time_synced == true` 时保持既有契约向后兼容（若携带可选整数 `"boot"` 则须匹配当前 `boot_id`，否则返 `"auth_boot_mismatch"`）；当 `time_synced == false` 且需验签时，强制要求签名 JSON 携带 `"boot"` 且等于当前 `boot_id`，缺失或不等返回 `"auth_boot_mismatch"`（`DEV_BYPASS` 无 `sig` 包不受影响）。
      - 在 `tests/host_c/test_host_runner.c` 与 `tests/test_cmd_auth.py` 同步更新并覆盖双 `"sig"`/双 `"cmd"` 重复键拒绝、已对时兼容及未对时跨 `boot_id` 重放拦截用例。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `default` 与 `default + prod` `idf.py build` 零新增警告

  - [x] 2.4 扩展 `"gw_net"` 原子 Blob `v2`（向后兼容 `v1`）与纯 C11 `ble_prov_core`（守住 `<= 512B` ATT 上限）支持可选 MQTT 账密 ([design.md §2.4.1, §2.4.2](design.md))
    - Meta: `Track: R | Redlines: #2, #3, #6 | Verify: full | Depends on: 2.3`
    - Files: `components/edge_storage/include/edge_storage.h`, `components/edge_storage/edge_config.c`, `components/ble_gateway/include/ble_prov_core.h`, `components/ble_gateway/ble_prov_core.c`, `tests/host_c/test_host_runner.c` (sync: `ai-workflow/STATES.md`)
    - Spec:
      - 升级 `gateway_net_config_t` 至 `GW_NET_CFG_VERSION = 2U`，在 `gateway_mqtt_cfg_t` 新增 `username[65]` 与 `password[65]`，通过显式 `pad[2]` 与 `_Static_assert(offsetof(gateway_net_config_t, crc32) == 432)` / `_Static_assert(sizeof(gateway_net_config_t) == 436)` 锁定零隐式填充；`edge_net_config_load()` 按 `blob_len` 同时支持 `v2` (`436B`) 与历史 `v1` (`308B`) 无损升级加载，`edge_net_config_save()` 维持无变更跳过 `nvs_commit()`，日志严禁输出 `wifi_pass` 与 `mqtt.password`。
      - 在 `ble_prov_core` 中**严格保持 `BLE_PROV_MAX_JSON_LEN = 512U`**（符合蓝牙 ATT 单属性 `512B` 硬上限），支持 `mqtt.username` 与 `mqtt.password` 可选字符串（`0..64B`，禁控制字符）并记录 `has_mqtt_username` / `has_mqtt_password` 标志；在 `test_host_runner.c` 补充 `v1 -> v2` 兼容加载、无变更防磨损及 `<= 512B` 配网 JSON 凭据边界单测。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `default` 与 `default + ble` `idf.py build` 零新增警告

  - [x] 2.5 扩展 `net_mqtt` 与 `Kconfig.projbuild` 支持可选 MQTT 账号密码认证与全链路脱敏 ([design.md §2.4.2](design.md))
    - Meta: `Track: R | Redlines: #3, #5, #6 | Verify: full | Depends on: 2.4`
    - Files: `components/net_mqtt/include/net_mqtt.h`, `components/net_mqtt/net_mqtt.c`, `main/Kconfig.projbuild` (sync: `ai-workflow/STATES.md`)
    - Spec:
      - 在 `main/Kconfig.projbuild` 新增 `CONFIG_GATEWAY_MQTT_USERNAME` 与 `CONFIG_GATEWAY_MQTT_PASSWORD`（默认空串 `""`，保持 Wokwi 默认 Broker 零改动）。
      - 在 `net_mqtt` 新增支持可选账号密码的 `net_mqtt_start_ex()` 与 `net_mqtt_reconfigure_ex()`（保留原 `net_mqtt_start()` / `net_mqtt_reconfigure()` 作为空凭据兼容包装），非空时配置 `esp_mqtt_client_config_t` 的 `credentials.username` 与 `credentials.authentication.password`，确保重连与切换握手期间凭据快照线程安全且日志零密码明文泄露。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `default` 与 `default + ble` `idf.py build` 零新增警告

  - [x] 2.6 在 `prov_txn`、`prov_worker` 与 `app_main` 打通 MQTT 账密快照合并、失败回滚与无条件覆盖启动加载 ([design.md §2.4.2](design.md))
    - Meta: `Track: R | Redlines: #3, #6 | Verify: full | Depends on: 2.5`
    - Files: `main/prov_txn.h`, `main/prov_txn.c`, `main/prov_worker.c`, `main/app_main.c`, `tests/host_c/test_host_runner.c` (sync: `ai-workflow/STATES.md`)
    - Spec:
      - 扩展 `prov_net_snapshot_t` 携带 `mqtt_username` 与 `mqtt_password`；在 `prov_txn.c` 的 `merge_target_config()` 中实现安全合并语义（`has_mqtt_username`/`password` 为真则覆盖/清空；未传时仅在 `mqtt_uri` 未变更时继承旧凭据，切换新 `mqtt_uri` 而未传账密时自动清空旧账密防跨 Broker 泄露），并在 `test_host_runner.c` 补充增量合并、清空、跨 URI 隔离与回滚恢复单测。
      - 在 `app_main.c` 加载有效 `"gw_net"` 时，只要 `net_cfg.has_mqtt && net_cfg.mqtt.uri[0] != '\0'`，**无条件采用 `net_cfg.mqtt.username` 与 `net_cfg.mqtt.password`（含空串 `""`）覆盖 Kconfig 默认值**，防止切到匿名 Broker 后回退泄漏编译期默认账密；在 `prov_worker.c` 完整接线 `net_mqtt_reconfigure_ex()` 与 `net_reset` 回退，临时快照用毕立即 `memset(0)`。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + 四配置 `idf.py build` 零新增警告

  - [x] 2.7 Checkpoint — M2 控制面竞态、防重放鉴权与私有 Broker 认证收口
    - Meta: `Track: N | Redlines: none | Verify: full | Depends on: 2.1, 2.2, 2.3, 2.4, 2.5, 2.6`
    - Files: none
    - Spec:
      - 复核全量宿主机单测与四配置构建，验证鉴权防重放、配网凭据合并回滚及全链路脱敏。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + 四配置 `idf.py build` 零新增警告
    - Hardware/Sim Gate: Wokwi 验证默认匿名 Broker 零回归；真机或本地鉴权 Mosquitto 验证错误 MQTT 密码返回 `MQTT_AUTH_FAILED` 并自动回滚恢复旧网

- [x] 3. Octal PSRAM 安全分流、Coredump 崩溃摘要与硬件/UI 可观测性 (`M3 / v1.5.2`: `G3`)
  - [x] 3.1 启用保持无 PSRAM 自动回退的 Octal PSRAM 分流与 NimBLE Host 任务栈余量加固 ([design.md §2.5.1](design.md))
    - Meta: `Track: R | Redlines: #1, #5, #6 | Verify: full | Depends on: 2.7`
    - Files: `sdkconfig.defaults`, `sdkconfig.defaults.ble`, `tests/test_partition_layout.py`
    - Spec:
      - 在 `sdkconfig.defaults` 启用 `CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP=y`、`CONFIG_MBEDTLS_DEFAULT_MEM_ALLOC=y` 并设 `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=4096`（保持 `CONFIG_SPIRAM_IGNORE_NOTFOUND=y` 与 `RESERVE_INTERNAL=32768`）；**严禁**启用无 PSRAM 时返回 `NULL` 的 `*_EXTERNAL_MEM_ALLOC` 强制外置项（守住不变量 #6）。
      - 在 `sdkconfig.defaults.ble` 显式声明 `CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_DEFAULT=y` 并将 `CONFIG_BT_NIMBLE_HOST_TASK_STACK_SIZE` 调升至 `5120`，保护 GATT Write + `cJSON` 解析栈余量；在 `tests/test_partition_layout.py` 增加对无损回退配置不变量的守护断言（不破坏既有断言）。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + 四配置 `idf.py build` 零新增警告

  - [x] 3.2 接入 `espcoredump` 组件与堆分配 Flash Coredump 崩溃摘要提取并在 `get_status` 暴露 ([design.md §2.5.2](design.md))
    - Meta: `Track: R | Redlines: #5, #6 | Verify: full | Depends on: 3.1`
    - Files: `main/CMakeLists.txt`, `main/app_main.c`, `main/cmd_handler.h`, `main/cmd_handler.c` (sync: `ai-workflow/STATES.md`)
    - Spec:
      - 在 `main/CMakeLists.txt` 的 `REQUIRES` 中补充 `espcoredump`；在 `main/app_main.c` 启动阶段（`#if CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH && CONFIG_ESP_COREDUMP_DATA_FORMAT_ELF`）通过 `calloc` 堆分配临时 `esp_core_dump_summary_t`（用毕立即 `free`），调用 `esp_core_dump_image_check()` 与 `esp_core_dump_get_summary()` 提取 `exc_task`、`exc_pc` 与 `ex_info.exc_cause`，在异常复位重启时自动写入一条 `GW_LOG_ERROR` `syslog`。
      - 通过 `cmd_handler_ctx_t` 向 `get_status` 向后兼容暴露 `coredump_valid`（布尔）及（有效时）`last_crash: {"task":"...","pc":"0x...","cause":N}`。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + 四配置 `idf.py build` 零新增警告

  - [x] 3.3 收敛 `modbus_rtu` 遵循离线退避且防 NVS 误覆写的上电继电器同步、`0x06` 异常帧快返与 `10ms` 帧间间隔 ([design.md §2.5.3](design.md))
    - Meta: `Track: R | Redlines: #1, #6 | Verify: full | Depends on: 3.2`
    - Files: `components/modbus_rtu/include/modbus_rtu.h`, `components/modbus_rtu/modbus_rtu.c`, `main/app_main.c`, `main/cmd_handler.c`, `tests/host_c/test_host_runner.c` (sync: `ai-workflow/STATES.md`)
    - Spec:
      - 在 `modbus_rtu.h` 统一定义 `MODBUS_RELAY_SLAVE_ADDR` (`0x01`) 与 `MODBUS_RELAY_REG_ADDR` (`0x0010`) 替换 `app_main.c` 与 `cmd_handler.c` 的重复宏；区分期望继电器态（供 `modbus_get_relay_state()` 与 NVS 持久化读取，防止上电未同步期间 `set_interval` 将 `relay=1` 误覆写为 `0`）与硬件已同步标记，上电写失败后仅在从站 `0x01` 非退避跳过周期（`skip_remaining == 0`）按需补偿重试，严禁击穿 `v1.3` 离线退避。
      - 将 `modbus_write_single_register()` 硬件读取改为两段式（先读 3B 头识别 `0x86` 异常帧补读 2B CRC 快返，正常回显补读 5B），将 `modbus_poll_all()` 在线从站帧间延时收敛至 `10ms`，并在 `test_host_runner.c` 补充 `0x06` 异常帧快返与上电继电器退避同步单测。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `idf.py build` 零新增警告

  - [x] 3.4 扩容 `160B` 在线发送缓冲支持遥测可选 `epoch`，并为 `gateway_ui` 接入 `ui_ctrl` TWDT 与 `< 250ms` 跃迁双角标指示 ([design.md §2.5.3, §2.5.4](design.md))
    - Meta: `Track: R | Redlines: #1, #5, #6 | Verify: full | Depends on: 3.3`
    - Files: `main/telemetry_service.c`, `tests/test_dual_channel_payload.py`, `components/gateway_ui/include/gateway_ui.h`, `components/gateway_ui/gateway_ui.c`, `components/gateway_ui/ui_screen_main.c` (sync: `ai-workflow/STATES.md`)
    - Spec:
      - 将 `telemetry_service.c` 中 `mqtt_live_task` 与 `mqtt_upload_task` 的在线单条 `json_buf` 扩容至 `160B`（防止 `116B + 19B > 128B` 越界丢包），仅在实时流或在线无积压直发历史流且 `net_mqtt_is_time_synced() == true` 时追加 `"epoch":<utc_sec>`（Flash v2/v3 离线缓存路径保持原格式不变）；在 `tests/test_dual_channel_payload.py` 同步校验 `160B` 在线含 `epoch` 上界与 `128B` v2 缓存槽上界。
      - 在 `gateway_ui.c` 的 `ui_ctrl_task` 注册 `esp_task_wdt_add(NULL)` 并每轮喂狗；在 `gateway_ui_state_t` 新增纯数据字段 `ble_window`、`ble_connected`、`prov_active`，由 `mqtt_upload_task` 在 `200ms` 外层循环监测状态跃迁并立即触发 `push_ui_snapshot()`（消除慢采样下超过 `10s` 息屏的刷新延迟）。
      - 在 `ui_screen_main.c` 将顶栏左标题精简为 `"ESP32-S3"`，并排无遮挡展示蓝牙/配网副角标（统一文案：`PROV...` / `BLE PHY` / `BLE REM` / `BLE ON`，空闲隐藏）与原有网络主角标（`SIM OFF` / `MQTT ON` 等）。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `default` 与 `default + ble` `idf.py build` 零新增警告

  - [x] 3.5 Checkpoint — M3 PSRAM 分流、崩溃摘要诊断与硬件/UI 可观测性收口
    - Meta: `Track: N | Redlines: none | Verify: full | Depends on: 3.1, 3.2, 3.3, 3.4`
    - Files: none
    - Spec:
      - 执行全量宿主机单测与四配置构建，对比开启 PSRAM 分流前后的 `internal_free_heap` / `internal_largest_block` 与 NimBLE Host 栈水位，并在 Wokwi 核验无/有 PSRAM 仿真启动、UI 双角标与 `get_status` 新增 `coredump_valid` 字段。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + 四配置 `idf.py build` 零新增警告
    - Hardware/Sim Gate: Wokwi 验证默认配置与无 PSRAM 降级正常启动、UI 息屏唤醒与遥测 `epoch` 字段；真机（`default + ble`）验证 `60s` 慢采样下长按 `PAGE` 3s 仍在 `< 250ms` 内并排显示 `BLE PHY` 副角标及内部 SRAM 余量提升

- [x] 4. 全仓架构文档与工作流索引对齐收口 (`M4 / v1.5.3`: `G4`)
  - [x] 4.1 同步更新 `README.md`、`docs/` 三篇架构专文与 `ai-workflow/MEMORY.md` 至 `v1.5` 真实实现
    - Meta: `Track: N | Redlines: none | Verify: smoke | Depends on: 3.5`
    - Files: `README.md`, `docs/freertos-dual-core-architecture.md`, `docs/flash-storage-write-and-delete.md`, `docs/project-overview-and-interview.md`, `ai-workflow/MEMORY.md`
    - Spec:
      - 更新 `README.md` 系统架构 Mermaid 图与说明：对齐 `s_history_queue`（深度 64）、独立 `cmd_task`（消费深度 16 `s_cmd_queue`）、`prov_worker`、`ble_gateway`（`ble_tx`）、MQTT 可选账号密码配置、未对时 `boot_id` 签名绑定及 `get_status` 新增 `coredump_valid`/`last_crash` 字段说明。
      - 更新 `docs/freertos-dual-core-architecture.md` 与 `docs/project-overview-and-interview.md`：修正停留在 `v1.0`–`v1.2` 的旧文件名/行号链接、单队列 `s_telemetry_queue`、单锁 `s_flash_mutex` 与 `mqtt_upload_task` 串行处理命令等过期描述，完整反映双核任务拓扑、三把独立互斥锁与双入口控制面架构。
      - 更新 `docs/flash-storage-write-and-delete.md`：在 NVS 章节补齐第 4 个独立命名空间 `"gw_net"`（`v2` 436B 原子 Blob，向后兼容 `v1` 308B）与 NimBLE 绑定持久化说明，并同步 v3 坏槽魔数、坏首槽保留细扫与模回绕扫描细节。
      - 更新 `ai-workflow/MEMORY.md`（保持 `<= 100` 行且完整保留 `AGENTS.md` 验证命令）：同步拆分后的 `main/` 与 `components/` 模块清单。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿（含 `test_ai_workflow_sync.py` 100 行预算与零控制字符检查）

  - [x] 4.2 Checkpoint — `v1.5` 全量四配置构建、宿主机单测、Wokwi 与真机回归冻结
    - Meta: `Track: N | Redlines: none | Verify: full | Depends on: 4.1`
    - Files: none
    - Spec:
      - 执行最终全量宿主机单测（无 `IDF_PATH` 与有 `IDF_PATH` 双模式）及四套隔离配置构建，完成 Wokwi 压测与真机回归核验，冻结 `v1.5` 里程碑。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + 四配置 `idf.py build` 零新增警告
    - Hardware/Sim Gate: Wokwi `tools/wokwi_stress_bench.py --mode quick` 零丢包零 TWDT 复位 + ESP32-S3 真机（`default + prod + ble`）验证私有 Broker 账号密码配网、PSRAM 分流堆余量与 Coredump 摘要查询
