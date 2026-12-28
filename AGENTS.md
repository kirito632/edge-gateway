# AGENTS.md

Guidance for coding agents working in `esp32-s3-edge-gateway` (ESP-IDF v5.4, FreeRTOS, LVGL, ESP32-S3 8MB Flash + Octal PSRAM).

## Engineering Invariants

1. **Dual-Core Partitioning & Watchdog Safety**: Core 1 owns `sensor_poll_task` and LVGL UI (`ui_ctrl_task` + `esp_lvgl_port`); Core 0 owns `mqtt_live_task`, `mqtt_upload_task` (offline replay), dedicated high-priority `cmd_task`, optional BLE `prov_worker_task` / `ble_tx_task`, `syslog_writer_task`, and asynchronous OTA (`edge_ota_task`). Blocking waits must be sliced (e.g., `<= 500ms`) and feed TWDT (`20s`) so neither core starves the watchdog.
2. **NOR Flash Ring Cache & Syslog Semantics**: Custom `cache` (`1MB @ 0x520000`) uses compact `cache_entry_v3_t` (`32B` fixed slots, `0x5A5AA5B6 -> 0x5A5AA5B0`, backward-compatible with v2 `cache_entry_t` `128B`, `0x5A5AA5A6 -> 0x5A5AA500`) protected by independent `s_cache_mutex`; `syslog` (`1MB @ 0x620000`) uses `syslog_entry_t` (`64B` fixed slots) protected by independent `s_syslog_mutex` (never nested with `s_cache_mutex`). Two-phase atomic commit and NOR `1 -> 0` bit-clearing logical deletion avoid unnecessary erases; empty detection relies solely on `s_cache_pending_cnt == 0`; cold-boot recovery scans sectors using 32-bit `[1, 0xFFFFFFFE]` modular wrap-around `seq_id` comparison (`edge_seq_is_newer`).
3. **Storage Tiering & NVS Wear Protection**: High-frequency telemetry/logs go to raw Flash ring partitions (`cache`/`syslog`); low-frequency persistent state is isolated across four NVS namespaces (`"gw_cfg"` for `poll_ms`/`relay` and `"gw_net"` for atomic v2 `gateway_net_config_t` `436B` blob backward-compatible with v1 `308B`, both protected by `s_cfg_mutex`; `"gw_sys"` for monotonic `boot_id`; `"gw_sec"` for `cmd_hmac_key`, plus NimBLE bonds when BLE is enabled), writing and calling `nvs_commit()` only when values actually change.
4. **At-Least-Once MQTT QoS1 & Decoupled Dual-Ingress Control Plane**: Historical telemetry and offline replay use synchronous QoS1 (`net_mqtt_publish_qos1_sync` with `s_puback_sem` + 16-slot `s_puback_ring` race guard) and call `edge_cache_ack()` / `edge_cache_ack_n()` **only** after Broker PUBACK (`ESP_OK`), while live snapshots use non-blocking QoS0 (`s_live_queue`). Downlink MQTT and BLE commands decouple via `s_cmd_queue` + `cJSON` to `cmd_task` (enforcing HMAC-SHA256 + `boot_id` anti-replay on MQTT and LE SC-Only + command whitelist on BLE).
5. **Dual-OTA Anti-Brick Rollback**: 8MB Flash uses dual 2.5MB OTA slots (`ota_0` @ `0x20000`, `ota_1` @ `0x2a0000`) with `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y`. New firmware boots in `PENDING_VERIFY` (deferring v3 cache migration) and calls `edge_ota_confirm_valid()` only after core task heartbeats (`sensor_poll`, `mqtt_live`, `mqtt_upload`, `cmd_task`), Wi-Fi/MQTT connection, and Broker ACK (`net_mqtt_has_broker_ack`) succeed within `CONFIG_GATEWAY_OTA_SELF_TEST_TIMEOUT_S`; panic, watchdog reset, or timeout rolls back to the previous valid slot.
6. **Hardware, Partition & Simulation Alignment**: `partitions.csv`, `sdkconfig.defaults` (plus `.ble` / `.prod` overlays), `diagram.json` (Wokwi GPIO mapping: ILI9341 `CS=10, RST=14, DC=9, MOSI=11, SCK=12, LED=8`; Buttons `NET=4, PAGE=5, UP=6, DN=7`), and `edge_storage` offset assumptions must stay strictly aligned. PSRAM offloading keeps `CONFIG_SPIRAM_IGNORE_NOTFOUND=y` (never `*_EXTERNAL_MEM_ALLOC`) for graceful degradation.

## Implementation Spec & Task Checklist

Track active milestone progress and frozen historical baselines solely via [specs/README.md](specs/README.md) (single source of truth for `Active Spec`).

## Verification Commands

```powershell
# 1. Host unit tests (cache ring v3/v2, command auth, BLE provisioning, Modbus & workflow sync)
python -m unittest discover -s tests -v

# 2. Firmware build (requires non-restricted environment on Windows to avoid WinError 623)
& "D:\Espressif\Initialize-Idf.ps1" -IdfId "esp-idf-026144417527726e07127a3d7f52a84c"
idf.py build
```

Wokwi simulation (`diagram.json` + `wokwi.toml`) and MQTTX end-to-end checks are recorded as `MANUAL` evidence unless scripted.

## AI Workflow

执行代码修改、功能开发或排错任务时，按 [ai-workflow/CORE.md](ai-workflow/CORE.md) 流程执行（双闸门、两级红线、证据标签），并读取 [ai-workflow/MEMORY.md](ai-workflow/MEMORY.md)、[ai-workflow/STATES.md](ai-workflow/STATES.md) 索引与 `ai-workflow/pitfalls/` 命中项。进度主记录见 [specs/README.md](specs/README.md) 指向的活跃 `tasks.md`。
纯问答或只读查询无需触发完整流程。规范冲突时以本文件的不变量与验证命令为准。

- **按需加载与闸门 2 回调**：禁止在编码阶段提前读取 `ai-workflow/reference/`、`plan-tasks`、`review-code` 或 `record-change`；显式要求“审核代码 / 审查实现 / Code Review”时按需加载 `review-code`（只读举证反例与收敛判停，不直接改业务代码）；任务交付时停在闸门 2，附上验证证据与待落盘清单（待回勾的 `tasks.md` 编号 + 待归档 `docs/changes/YYYYMMDD-<slug>.md` 路径），**禁止在用户回复 `验收通过` 前提前回勾 `tasks.md` 或写归档正文**，收到 `验收通过` 后再回调回勾并按需加载 `record-change` 落盘。
