# AGENTS.md

Guidance for coding agents working in `esp32-s3-edge-gateway` (ESP-IDF v5.4, FreeRTOS, LVGL, ESP32-S3 8MB Flash + Octal PSRAM).

## Engineering Invariants

1. **Dual-Core Partitioning & Watchdog Safety**: Core 1 owns `sensor_poll` and LVGL UI; Core 0 owns `mqtt_upload`, offline replay, and asynchronous OTA (`edge_ota_task`). Blocking waits must be sliced (e.g., `<= 500ms`) and feed TWDT (`20s`) so neither core starves the watchdog.
2. **NOR Flash Ring Cache Semantics (`cache_entry_t` v2)**: Custom `cache` (`1MB @ 0x520000`) and `syslog` (`1MB @ 0x620000`) partitions use `128B` fixed slots protected by `s_flash_mutex`. Logical deletion uses NOR `1 -> 0` bit clearing (`0x5A5AA5A6 -> 0x5A5AA500`) to avoid unnecessary erases; empty detection relies solely on `s_cache_pending_cnt == 0`; cold-boot recovery scans full partition by monotonic `seq_id` (`min_valid_seq`/`max_seq`).
3. **Storage Tiering & NVS Wear Protection**: High-frequency telemetry/logs go to raw Flash ring partitions (`cache`/`syslog`); low-frequency runtime parameters (`poll_ms`, `relay`) go to NVS namespace `"gw_cfg"`, writing and calling `nvs_commit()` only when values actually change.
4. **At-Least-Once MQTT QoS1 & Decoupled Downlink**: Telemetry and offline replay use synchronous QoS1 (`net_mqtt_publish_qos1_sync` with PUBACK semaphore + `s_last_puback_msg_id` race guard) and call `edge_cache_ack()` **only** after Broker PUBACK (`ESP_OK`). Downlink commands decouple via `s_cmd_queue` + `cJSON` and reply on `cmd_ack`.
5. **Dual-OTA Anti-Brick Rollback**: 8MB Flash uses dual 2.5MB OTA slots (`ota_0` @ `0x20000`, `ota_1` @ `0x2a0000`) with `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y`. New firmware boots in `PENDING_VERIFY` and calls `edge_ota_confirm_valid()` only after both core task heartbeats and Wi-Fi readiness succeed within `CONFIG_GATEWAY_OTA_SELF_TEST_TIMEOUT_S`; panic, watchdog reset, or timeout rolls back to the previous valid slot.
6. **Hardware, Partition & Simulation Alignment**: `partitions.csv`, `sdkconfig.defaults`, `diagram.json` (Wokwi GPIO mapping: ILI9341 `CS=10, RST=14, DC=9, MOSI=11, SCK=12, LED=8`; Buttons `NET=4, PAGE=5, UP=6, DN=7`), and `edge_storage` offset assumptions must stay strictly aligned. PSRAM keeps `CONFIG_SPIRAM_IGNORE_NOTFOUND=y` for graceful degradation.

## Implementation Spec & Task Checklist

Track active milestone progress via [specs/README.md](specs/README.md) (currently [specs/v1.1/tasks.md](specs/v1.1/tasks.md); historical v1.0 baseline frozen in [specs/v1.0/tasks.md](specs/v1.0/tasks.md)).

## Verification Commands

```powershell
# 1. Host unit tests (cache ring v2 & NOR Flash boundary recovery)
python -m unittest discover -s tests -v

# 2. Firmware build (requires non-restricted environment on Windows to avoid WinError 623)
& "D:\Espressif\Initialize-Idf.ps1" -IdfId "esp-idf-026144417527726e07127a3d7f52a84c"
idf.py build
```

Wokwi simulation (`diagram.json` + `wokwi.toml`) and MQTTX end-to-end checks are recorded as `MANUAL` evidence unless scripted.

## AI Workflow

执行代码修改、功能开发或排错任务时，按 [ai-workflow/CORE.md](ai-workflow/CORE.md) 流程执行（双闸门、两级红线、证据标签），并读取 [ai-workflow/MEMORY.md](ai-workflow/MEMORY.md)、[ai-workflow/STATES.md](ai-workflow/STATES.md) 索引与 `ai-workflow/pitfalls/` 命中项。进度主记录见 [specs/README.md](specs/README.md) 指向的活跃 `tasks.md`。
纯问答或只读查询无需触发完整流程。规范冲突时以本文件的不变量与验证命令为准。

- **按需加载与闸门 2 回调**：禁止在编码阶段提前读取 `ai-workflow/reference/` 或 `record-change`；任务交付时停在闸门 2，附上验证证据与待落盘清单（待回勾的 `tasks.md` 编号 + 待归档 `docs/changes/YYYYMMDD-<slug>.md` 路径），**禁止在用户回复 `验收通过` 前提前回勾 `tasks.md` 或写归档正文**，收到 `验收通过` 后再回调回勾并按需加载 `record-change` 落盘。
