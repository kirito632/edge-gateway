# 项目长期记忆 (MEMORY.md)

> 每个任务 Step 1 必读，保持 **≤100 行**；一次性调试细节进 `pitfalls/`，模块状态契约进 `STATES.md`。
> 工程不变量与验证命令的权威来源是项目根 `AGENTS.md`；发现不一致时在交付说明中列出，“验收通过”后按 `AGENTS.md` 修正本文件。

```yaml
status: initialized
last_updated: 2026-11-30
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
  - `main/app_main.c`：双核调度（Core 1 `sensor_poll`/UI，Core 0 `mqtt_upload`/补传）、队列解耦、TWDT(20s)
  - `components/modbus_rtu/`：CRC16、RS485 收发与 `SIMULATE_SENSOR` 模拟采集
  - `components/edge_storage/`：自定义 `cache`/`syslog` 分区环形缓存与 NVS `"gw_cfg"` 参数持久化
  - `components/edge_ota/`：双分区 HTTP/HTTPS OTA 异步升级与 Bootloader `PENDING_VERIFY` 防变砖回滚
  - `components/net_mqtt/`：Wi-Fi STA 自动重连（默认 `Wokwi-GUEST`）与 `esp-mqtt`（`broker.emqx.io`）
  - `components/gateway_ui/`：LVGL + `esp_lcd_ili9341` 主界面/日志页与 10s 空闲息屏
- 敏感文件（全规范唯一清单）：`.env*`、`*.key`、`*.pem`、`secrets*`、真实生产 Wi-Fi/MQTT 凭据与 NVS `"gw_sec"/"cmd_hmac_key"` 生产密钥
- 生产配置分层：`sdkconfig.defaults` 保持 Wokwi 开箱可用；生产安全叠加层为 `sdkconfig.defaults.prod`（MQTTS、HTTPS-only OTA、强制指令验签、应用镜像签名校验，签名私钥不入库）
- 进度与规范守护：里程碑进度主记录见 `specs/README.md` 指向的活跃 `specs/<ver>/tasks.md`；规范防漂移由 `tests/test_ai_workflow_sync.py` 守护

## 二、不变量 → 代码落点（内容以 AGENTS.md 为准，此处只做索引）

| AGENTS 不变量 | 主要代码 / 配置 | 守护测试 / 验证方式 |
|---|---|---|
| #1 双核分工与看门狗 | `main/app_main.c`、`components/gateway_ui/` | `idf.py build` + Wokwi 仿真（`MANUAL`） |
| #2 NOR Flash 环形缓存 v2 | `components/edge_storage/edge_storage.c`、`partitions.csv` | `tests/test_c_host_suite.py` |
| #3 存储分层与 NVS 磨损保护 | `components/edge_storage/edge_storage.c` | `idf.py build` + Wokwi/MQTT 持久化验证（`MANUAL`） |
| #4 QoS1 PUBACK 与下行解耦 | `components/net_mqtt/net_mqtt.c`、`main/app_main.c` | `idf.py build` + Wokwi/MQTTX 联调（`MANUAL`） |
| #5 双 OTA 防变砖回滚 | `components/edge_ota/edge_ota.c`、`partitions.csv`、`sdkconfig.defaults` | `idf.py build` + Wokwi/MQTT OTA 自检（`MANUAL`） |
| #6 硬件/分区/仿真对齐 | `partitions.csv`、`sdkconfig.defaults`、`diagram.json` | `idf.py build` + Wokwi 外设核对（`MANUAL`） |

## 三、高频避坑

- ⚠️ 修改 `sdkconfig.defaults` 后若已有 `sdkconfig`，需删除旧 `sdkconfig` 或用 `idf.py reconfigure` 才会生效 —— `#esp-idf`
- ⚠️ 修改 `partitions.csv` 或 GPIO 映射属红线，须同步检查 `diagram.json` 与 `edge_storage` 偏移假设 —— `#hardware`
- ⚠️ Windows 受限沙箱调用 ESP-IDF 工具链会触发 `WinError 623` DLL 重定位，`idf.py build` 需在非受限环境执行 —— `#windows #esp-idf`
- ⚠️ PowerShell 双引号字符串里的反引号是转义符（`` `a`` = 响铃符、`` `n`` = 换行），写含反引号的 Markdown 必须用编辑工具或单引号/Python —— `#shell #encoding`
- ⚠️ `wokwi-cli` 位于 `$env:USERPROFILE\.wokwi\bin\wokwi-cli.exe`（已在 User `PATH` 中）且需连接 Wokwi 云端 API，必须在非沙箱（`BypassSandbox: true`）下运行 —— `#windows #wokwi`
