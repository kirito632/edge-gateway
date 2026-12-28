# 项目长期记忆 (MEMORY.md)

> 每个任务 Step 1 必读，保持 **≤100 行**；一次性调试细节进 `pitfalls/`，模块状态契约进 `STATES.md`。
> 工程不变量与验证命令的权威来源是项目根 `AGENTS.md`；发现不一致时在交付说明中列出，“验收通过”后按 `AGENTS.md` 修正本文件。

```yaml
status: initialized
last_updated: 2026-12-27
```

## 一、Day 0 定标

- 项目名：`esp32-s3-edge-gateway`（工业边缘网关固件）
- 语言与运行时：C（ESP-IDF v5.4, FreeRTOS, LVGL, ESP32-S3 8MB Flash + Octal PSRAM）+ Python 3 宿主机单测
- 宿主系统与 shell：Windows + PowerShell（读写 UTF-8 显式加 `-Encoding utf8`；检索优先 `git grep -n` 自动排除 `build/` 与 `managed_components/`）
- 环境激活：`& "D:\Espressif\Initialize-Idf.ps1" -IdfId "esp-idf-026144417527726e07127a3d7f52a84c"`
- 验证命令（与 `AGENTS.md` 一致）：
  - 宿主机单测：`python -m unittest discover -s tests -v`
  - 固件构建：`idf.py build`（验证编译链接、零新增警告与分区/内存占用）
  - 联调仿真（`MANUAL`）：Wokwi（`diagram.json` + `wokwi.toml`）验证串口日志、MQTTX 与 ILI9341 界面
- 模块布局：
  - `main/`：`app_main.c`（装配/Coredump 摘要）、`telemetry_service.c`（双核双通道遥测）、`cmd_handler.c`/`cmd_auth.c`（独立 `cmd_task` 与 HMAC+`boot_id` 鉴权）、`prov_txn.c`/`prov_worker.c`（配网状态机与编排）、`ota_self_test.c`
  - `components/modbus_rtu/`：CRC16、RS485 半双工、离线退避/继电器补偿同步与 `SIMULATE_SENSOR` 模拟采集
  - `components/edge_storage/`：`cache` v3/v2 环形缓存、`syslog` 异步日志与 NVS 四命名空间（`gw_cfg`/`gw_net` v2/`gw_sys`/`gw_sec`）
  - `components/ble_gateway/`：NimBLE LE SC-Only、双 GATT 服务、Core 0 `ble_tx` 与纯 C11 `ble_prov_core`
  - `components/edge_ota/`：双分区 HTTP/HTTPS OTA 异步升级、防降级与 Bootloader `PENDING_VERIFY` 防变砖回滚
  - `components/net_mqtt/`：Wi-Fi STA 切换握手/上行闸门、SNTP 与 `esp-mqtt`（QoS0/QoS1/MQTTS/可选账密）
  - `components/gateway_ui/`：LVGL + `esp_lcd_ili9341` 双页、`ui_ctrl` TWDT、顶栏 BLE 双角标、Passkey 与 10s 息屏
- 敏感文件（全规范唯一清单）：`.env*`、`*.key`、`*.pem`、`secrets*`、真实生产 Wi-Fi/MQTT 凭据与 NVS `"gw_sec"/"cmd_hmac_key"` 生产密钥
- 生产配置分层：`sdkconfig.defaults` 保持 Wokwi 开箱可用并启用无损回退 PSRAM 分流；叠加层为 `sdkconfig.defaults.ble`（NimBLE）与 `sdkconfig.defaults.prod`（MQTTS/HTTPS-only OTA/强制验签/镜像签名）
- 进度与规范守护：里程碑进度主记录见 `specs/README.md` 指向的活跃 `specs/<ver>/tasks.md`；规范防漂移由 `tests/test_ai_workflow_sync.py` 守护

## 二、不变量 → 代码落点（内容以 AGENTS.md 为准，此处只做索引）

| AGENTS 不变量 | 主要代码 / 配置 | 守护测试 / 验证方式 |
|---|---|---|
| #1 双核分工与看门狗 | `main/telemetry_service.c`、`main/cmd_handler.c`、`components/gateway_ui/` | `idf.py build` + Wokwi 仿真（`MANUAL`） |
| #2 NOR Flash 环形缓存与日志 | `components/edge_storage/edge_storage.c`、`components/edge_storage/edge_syslog.c`、`partitions.csv` | `tests/test_c_host_suite.py` |
| #3 存储分层与 NVS 磨损保护 | `components/edge_storage/edge_config.c`、`components/edge_storage/edge_storage.c` | `tests/test_c_host_suite.py` + `idf.py build` |
| #4 QoS1 PUBACK 与双入口控制解耦 | `components/net_mqtt/net_mqtt.c`、`main/telemetry_service.c`、`main/cmd_handler.c` | `tests/test_c_host_suite.py` + `tests/test_cmd_auth.py` + Wokwi/MQTTX（`MANUAL`） |
| #5 双 OTA 防变砖回滚 | `components/edge_ota/edge_ota.c`、`main/ota_self_test.c`、`partitions.csv`、`sdkconfig.defaults` | `tests/test_cmd_auth.py` + `idf.py build` + OTA 自检（`MANUAL`） |
| #6 硬件/分区/仿真对齐 | `partitions.csv`、`sdkconfig.defaults`、`diagram.json` | `tests/test_partition_layout.py` + `tests/test_modbus_protocol.py` + Wokwi（`MANUAL`） |

## 三、高频避坑

- ⚠️ 修改 `sdkconfig.defaults` 后若已有 `sdkconfig`，需删除旧 `sdkconfig` 或用 `idf.py reconfigure` 才会生效 —— `#esp-idf`
- ⚠️ 修改 `partitions.csv` 或 GPIO 映射属红线，须同步检查 `diagram.json` 与 `edge_storage` 偏移假设 —— `#hardware`
- ⚠️ Windows 受限沙箱调用 ESP-IDF 工具链会触发 `WinError 623` DLL 重定位，`idf.py build` 需在非受限环境执行 —— `#windows #esp-idf`
- ⚠️ PowerShell 双引号字符串里的反引号是转义符（`` `a`` = 响铃符、`` `n`` = 换行），写含反引号的 Markdown 必须用编辑工具或单引号/Python —— `#shell #encoding`
- ⚠️ `wokwi-cli` 位于 `$env:USERPROFILE\.wokwi\bin\wokwi-cli.exe`（已在 User `PATH` 中）且需连接 Wokwi 云端 API，必须在非沙箱（`BypassSandbox: true`）下运行 —— `#windows #wokwi`
