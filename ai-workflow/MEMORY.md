# 项目长期记忆 (MEMORY.md)

> 每个任务 Step 1 必读，保持 **≤100 行**；一次性调试细节进 `pitfalls/`，模块状态契约进 `STATES.md`。

```yaml
status: initialized
last_updated: 2026-11-25
```

## 一、Day 0 定标

- 项目名：`esp32-s3-edge-gateway`
- 语言与运行时：C (ESP-IDF v5.4, FreeRTOS, LVGL, ESP32-S3 8MB Flash + Octal PSRAM)
- 宿主系统与 shell：Windows + PowerShell
- 环境激活：`& "D:\Espressif\Initialize-Idf.ps1" -IdfId "esp-idf-026144417527726e07127a3d7f52a84c"`
- 构建 / 冒烟基线：`idf.py build`（验证编译链接、零新增警告与分区/内存占用）
- 全量测试命令：`python -m unittest discover -s tests -v`（宿主机存储算法与 NOR Flash 边界单测）+ Wokwi 仿真（`diagram.json` + `wokwi.toml`）验证串口日志与 ILI9341 界面
- 模块布局：
  - `main/app_main.c`：双核调度（Core 1 `sensor_poll`/UI，Core 0 `mqtt_upload`/补传）、队列解耦、TWDT(20s)
  - `components/modbus_rtu/`：CRC16、RS485 收发与 `SIMULATE_SENSOR` 模拟采集
  - `components/edge_storage/`：自定义 `cache`/`syslog` 分区环形缓存（CRC32、互斥锁、NOR 位清零删除、倒序日志）与 NVS `"gw_cfg"` 参数持久化
  - `components/edge_ota/`：双分区 HTTP/HTTPS OTA 异步升级与 Bootloader `PENDING_VERIFY` 防变砖回滚封装
  - `components/net_mqtt/`：Wi-Fi STA 自动重连（默认 `Wokwi-GUEST`）与 `esp-mqtt`（`broker.emqx.io`）
  - `components/gateway_ui/`：LVGL + `esp_lcd_ili9341` 主界面/日志页与 10s 空闲息屏
- 硬件与分区约束：
  - `partitions.csv`：`otadata`(8KB @ `0xf000`)、`ota_0`(2.5MB @ `0x20000`)、`ota_1`(2.5MB @ `0x2a0000`)、`cache`(1MB @ `0x520000`, `0x80`)、`syslog`(1MB @ `0x620000`, `0x81`)
  - Wokwi GPIO：ILI9341(`CS=10, RST=14, DC=9, MOSI=11, SCK=12, LED=8`)；按键(`NET=4, PAGE=5, UP=6, DN=7`)
- 敏感文件：真实 Wi-Fi/MQTT 凭据（勿提交生产密钥）、`*.key`、`*.pem`

## 二、关键技术决策

- 2026-11-23：采用自定义 `cache`/`syslog` 原始 Flash 分区 + NOR 位清零逻辑删除，避免频繁擦除 —— `partitions.csv`, `components/edge_storage/`
- 2026-11-23：PSRAM 启用 `CONFIG_SPIRAM_IGNORE_NOTFOUND=y`，兼容无 PSRAM 硬件降级 —— `sdkconfig.defaults`
- 2026-11-23：MQTT 补传与遥测改用 `net_mqtt_publish_qos1_sync`（PUBACK 信号量 + `s_last_puback_msg_id` 防双核抢占竞态），仅收到 Broker PUBACK 后才 `edge_cache_ack()`；下行控制走 `s_cmd_queue` + 内置 `cJSON` 解耦并回传 `cmd_ack` —— `components/net_mqtt/`, `main/app_main.c`
- 2026-11-23：采用存储分层架构：高频遥测/日志用自定义原始 Flash 环形分区（`cache`/`syslog`），低频运行参数（`poll_ms`/`relay`）存 NVS `"gw_cfg"` 命名空间，写入前比对变更按需 `nvs_commit` 降磨损 —— `components/edge_storage/`, `main/app_main.c`
- 2026-11-23：`cache_entry_t` 升级 v2（`0x5A5AA5A6` + 单调 `seq_id`），全分区扫描按 `min_valid_seq`/`max_seq` 恢复队头与写指针，修复掉电回绕乱序与满队列判空，配套 `tests/test_cache_ring_recovery.py` 宿主机单测 —— `components/edge_storage/edge_storage.c`, `tests/`
- 2026-11-25：8MB Flash 切双 OTA 槽（`ota_0`/`ota_1` 各 2.5MB），启用 `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y` 与 `CONFIG_ESP_HTTPS_OTA_ALLOW_HTTP=y`；新增 `components/edge_ota/` 独立 Core 0 异步升级任务，上电 `PENDING_VERIFY` 等待双核心任务心跳 + Wi-Fi 就绪（默认 60s）确认有效，超时/崩溃自动回滚；MQTT 新增 `ota`/`rollback` 指令并扩展 `get_status` —— `partitions.csv`, `sdkconfig.defaults`, `components/edge_ota/`, `main/app_main.c`

## 三、高频避坑

- ⚠️ 修改 `sdkconfig.defaults` 后若已有 `sdkconfig`，需删除旧 `sdkconfig` 或用 `idf.py reconfigure` 才会生效 —— `#esp-idf`
- ⚠️ 修改 `partitions.csv` 或 GPIO 映射属红线，须同步检查 `diagram.json` 与 `edge_storage` 偏移假设 —— `#hardware`
- ⚠️ Windows 受限沙箱调用 ESP-IDF 工具链会触发 `WinError 623` DLL 重定位，`idf.py build` 需在非受限环境执行 —— `#windows #esp-idf`
