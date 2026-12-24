# ESP32-S3 Industrial Edge Gateway

基于 **ESP32-S3 + ESP-IDF v5.4 + FreeRTOS + LVGL** 的工业物联网边缘网关，支持 **Wokwi 无硬件全链路仿真** 与真实硬件部署。覆盖双核并发调度、Modbus RTU (RS485) / 模拟采集、NOR Flash 断网环形缓存与异步系统日志、双通道 MQTT（QoS0 实时直发 + QoS1 可靠补传）、HMAC-SHA256 下行指令鉴权、NimBLE LE SC-Only 安全动态配网与自定义 GATT 运维服务、双分区防变砖 OTA 回滚、ILI9341 LVGL 本地人机界面及 Flash Coredump 故障留痕。

## 系统架构

### 1. 双核与数据流架构

```mermaid
flowchart LR
    subgraph Core1["Core 1 (采集与人机交互)"]
        SP["sensor_poll_task\n(Modbus RTU / 模拟采集)"]
        UI["ui_ctrl + esp_lvgl_port\n(ILI9341 脏刷新 / 4键中断 / 10s息屏)"]
    end

    subgraph IPC["FreeRTOS 队列解耦"]
        QL["s_live_queue\n(深度 1 覆写)"]
        QH["s_history_queue\n(深度 64 FIFO)"]
        QC["s_cmd_queue\n(深度 16 / 513B)"]
        QP["s_prov_queue\n(深度 4 配网事务)"]
        QLog["s_log_queue\n(深度 32 异步日志)"]
    end

    subgraph Core0["Core 0 (网络、控制面、BLE、存储与升级)"]
        ML["mqtt_live_task\n(QoS0 非阻塞直发)"]
        MU["mqtt_upload_task\n(QoS1 补传 / OTA自检 / UI跃迁推送)"]
        CMD["cmd_task (优先级 5)\n(MQTT/BLE 双入口鉴权与分发)"]
        PROV["prov_worker\n(两阶段试连配网与上行闸门)"]
        BLE["ble_gateway (ble_tx)\n(NimBLE LE SC-Only / 双 GATT 服务)"]
        SL["syslog_wr\n(低优先级批量落盘)"]
        OTA["edge_ota_task\n(按需异步下载升级)"]
    end

    subgraph Storage["8MB NOR Flash 分区"]
        Cache["cache (1MB)\n环形缓存 v3/v2 (s_cache_mutex)"]
        Syslog["syslog (1MB)\n异步环形日志 v2 (s_syslog_mutex)"]
        NVS["nvs (24KB)\ngw_cfg / gw_net / gw_sys / gw_sec + BLE绑定"]
        OTAPart["ota_0 / ota_1 (各 2.5MB)\n双槽回滚 + coredump (64KB)"]
    end

    subgraph Ext["外部设备与云端"]
        RS485["RS485 Modbus 从站\n或 SIMULATE_SENSOR"]
        LCD["ILI9341 2.8 寸 SPI 屏\n+ 4 颗物理按键"]
        Broker["MQTT / MQTTS Broker\n与 HTTP/HTTPS OTA Server"]
        Phone["BLE 手机端\n(配网 / 状态 / 运维)"]
    end

    RS485 <--> SP
    LCD <--> UI
    SP --> QL --> ML --> Broker
    SP --> QH --> MU
    MU <--> Cache
    CMD <--> NVS
    PROV <--> NVS
    Broker --> QC --> CMD
    Phone <--> BLE
    BLE --> QC
    BLE --> QP --> PROV
    CMD --> OTA --> OTAPart
    Broker <--> MU
    Broker <--> CMD
    SP -.-> QLog
    MU -.-> QLog
    CMD -.-> QLog
    UI -.-> QLog
    QLog --> SL --> Syslog
    Syslog -.-> UI
```

核心设计不变量：
- **双核分工与看门狗安全**：Core 1 负责传感器轮询与 LVGL 界面刷新（含 `ui_ctrl` 接入 TWDT）；Core 0 负责 MQTT 双通道传输、独立高优先级 `cmd_task`、配网事务 `prov_worker`、BLE `ble_tx`、异步日志落盘与 OTA。阻塞等待按 `<= 500ms` 分片并定时喂硬件任务看门狗（TWDT `20s`）。
- **双通道遥测与断网续传**：每次采样生成同源 `(boot_id, seq)` 与传感器质量掩码（在线且 SNTP 已对时时可选附带 `"epoch"`）；实时流经 QoS0 非阻塞直发，历史/断网数据写入 `cache` 分区并在联网后经同步 QoS1 补传，**仅在收到 Broker PUBACK 后**执行 NOR Flash `1 -> 0` 位清零逻辑删除。
- **双分区防变砖 OTA 与安全边界**：新固件首次启动处于 `PENDING_VERIFY` 状态，须在超时窗口（默认 `60s`）内完成核心任务心跳、Wi-Fi、MQTT 连接与 Broker ACK 自检，否则自动回滚至上一有效分区。私有 MQTT Broker 支持可选 `CONFIG_GATEWAY_MQTT_USERNAME` / `CONFIG_GATEWAY_MQTT_PASSWORD` 与 `"gw_net"` v2（兼容 v1）动态配网；下行指令鉴权拒绝全树重复键，且 SNTP 未对时时强制签名绑定持久化 `boot_id` 防跨重启重放。

### 2. 目录结构与模块职责

```text
esp32-s3-edge-gateway/
├── main/
│   ├── app_main.c              # 系统初始化编排、复位原因与 coredump 分区探测
│   ├── telemetry_service.c     # sensor_poll / mqtt_live / mqtt_upload 任务与双通道遥测
│   ├── cmd_handler.c           # MQTT/BLE 双入口认证解耦、命令白名单与回执分发
│   ├── cmd_auth.c              # MQTT 下行指令 HMAC-SHA256 验签与 16 槽位 nonce 防重放
│   ├── prov_txn.c              # 纯 C11 两阶段配网事务状态机（宿主机单测覆盖）
│   ├── prov_worker.c           # Core 0 配网事务编排、上行闸门与物理维护窗口处理
│   ├── ota_self_test.c         # PENDING_VERIFY 态多维健康自检与超时回滚闭环
│   └── Kconfig.projbuild       # Wi-Fi / MQTT / BLE / Modbus / OTA / UI 全部菜单配置项
├── components/
│   ├── modbus_rtu/             # RS485 半双工互斥、CRC16、异常帧快返与无硬件模拟采集
│   ├── edge_storage/           # cache 紧凑环形缓存 v3/v2、异步 syslog v2 与 NVS 分层（gw_cfg/gw_net）
│   ├── net_mqtt/               # Wi-Fi STA 切换握手/上行闸门、SNTP 对时、esp-mqtt (QoS0/QoS1/MQTTS)
│   ├── ble_gateway/            # NimBLE LE SC-Only 安全传输、双 GATT 服务与纯 C11 ble_prov_core
│   ├── edge_ota/               # 双分区异步 HTTP/HTTPS OTA、防降级拦截与回滚控制
│   └── gateway_ui/             # ILI9341 BSP、LVGL 脏检查按需重绘、PAGE 长按 3s 与 Passkey 覆盖层
├── tests/                      # Python + 宿主机 C 单元测试套件（缓存/Modbus/BLE协议/鉴权/分区）
├── specs/                      # 里程碑设计文档与任务清单（入口见 specs/README.md）
├── docs/                       # 架构深入说明与历史工程变更归档
├── partitions.csv              # 自定义 8MB Flash 分区表
├── sdkconfig.defaults          # Wokwi 开箱即用默认配置（BLE 默认关闭）
├── sdkconfig.defaults.ble      # NimBLE LE SC-Only 配网与 Wi-Fi/BLE 共存叠加层
├── sdkconfig.defaults.prod     # 生产安全叠加层（MQTTS / HTTPS OTA / 强制验签 / 镜像签名）
├── diagram.json                # Wokwi 电路连线与外设仿真拓扑
└── wokwi.toml                  # Wokwi 固件加载配置
```

### 3. 8MB Flash 分区布局 (`partitions.csv`)

| 分区名 | 类型 / 子类型 | 起始偏移 | 大小 | 用途 |
|---|---|---|---|---|
| `nvs` | `data / nvs` | `0x9000` | `24 KB` | 业务参数 (`gw_cfg`)、网络凭据原子 Blob (`gw_net`)、重启计数 (`gw_sys`)、密钥 (`gw_sec`) 与 NimBLE 绑定 |
| `otadata` | `data / ota` | `0xF000` | `8 KB` | Bootloader OTA 启动槽位与 `PENDING_VERIFY` 状态 |
| `phy_init` | `data / phy` | `0x11000` | `4 KB` | Wi-Fi/RF 校准数据 |
| `ota_0` | `app / ota_0` | `0x20000` | `2.5 MB` | 应用固件槽位 0 |
| `ota_1` | `app / ota_1` | `0x2A0000` | `2.5 MB` | 应用固件槽位 1 |
| `cache` | `data / 0x80` | `0x520000` | `1 MB` | 断网遥测环形缓存（v3 紧凑 32B 槽位，兼容 v2 128B） |
| `syslog` | `data / 0x81` | `0x620000` | `1 MB` | 异步掉电环形系统日志（v2 64B 槽位，支持倒序翻页） |
| `coredump` | `data / coredump` | `0x720000` | `64 KB` | 崩溃 ELF Coredump（CRC32 校验） |

### 4. 硬件与 Wokwi 外设引脚映射 (`diagram.json`)

| 外设 | 信号 / 按键 | ESP32-S3 GPIO | Wokwi 快捷键 | 说明 |
|---|---|---|---|---|
| **ILI9341 2.8" SPI** | `CS` / `DC` / `RST` / `MOSI` / `SCK` / `LED` | `10` / `9` / `14` / `11` / `12` / `8` | — | SPI 20MHz，背光独立控制 |
| **红色按键 `btn_net`** | `NET OFF/ON` | `GPIO 4` | `N` | 切换模拟断网 / 恢复联网 |
| **蓝色按键 `btn_page`** | `PAGE/WAKE` | `GPIO 5` | `P` | 短按松手切换实时主界面 ↔ Syslog / 息屏唤醒；**长按 3s** 拉起 BLE `PHYSICAL` 维护窗口 |
| **绿色按键 `btn_up`** | `LOG UP` | `GPIO 6` | `U` | 日志页向上滚动 |
| **黄色按键 `btn_down`** | `LOG DN` | `GPIO 7` | `D` | 日志页向下滚动 |

---

## 如何启动

### 前置依赖

- **ESP-IDF v5.4**（目标芯片 `esp32s3`）
- **Python 3**（用于宿主机单元测试与 ESP-IDF 工具链）
- **仿真运行（二选一）**：VS Code 安装 **Wokwi Simulator** 插件，或安装命令行工具 `wokwi-cli`
- **联调客户端（可选）**：[MQTTX](https://mqttx.app/) 或 `mosquitto_sub` / `mosquitto_pub`

### 1. 编译固件（默认 Wokwi 仿真配置）

默认 `sdkconfig.defaults` 已启用 `SIMULATE_SENSOR=y`、Wi-Fi `Wokwi-GUEST` 及公共 Broker `mqtt://broker.emqx.io:1883`，可直接编译并进入仿真：

```powershell
# 1. 激活 ESP-IDF v5.4 环境（Windows PowerShell 示例，请按本机安装路径调整）
& "D:\Espressif\Initialize-Idf.ps1" -IdfId "esp-idf-026144417527726e07127a3d7f52a84c"

# 2. （可选）通过菜单调整 Wi-Fi / MQTT / RS485 / OTA / UI 配置
idf.py menuconfig

# 3. 编译固件
idf.py build
```

> 提示：若修改了 `sdkconfig.defaults` 且目录中已存在旧 `sdkconfig`，需先执行 `idf.py reconfigure`（或删除旧 `sdkconfig`）后再编译。

### 2. 方式一：在 Wokwi 中无硬件仿真启动

1. **VS Code 图形界面启动**（推荐，可同时观察 ILI9341 屏幕与按键交互）：
   - 在 VS Code 中打开 `diagram.json`，点击右上角绿色 **Start Simulation** 按钮。
2. **命令行启动**（无头/串口自动化验证）：
   ```powershell
   wokwi-cli .
   ```
3. **快速功能验证**：
   - **双核与上报**：观察串口日志，`sensor_poll` 运行在 **Core 1**，`mqtt_live` / `mqtt_upload` 运行在 **Core 0**；自动连接 `Wokwi-GUEST` 与 `broker.emqx.io` 后开始上报模拟温湿度与光照。
   - **断网缓存与补传**：按红色 **`NET OFF/ON` 键（快捷键 `N`）** 切入模拟断网（屏幕显示 `SIM OFF`），观察 Flash `Cache` 计数递增；再次按下 **`N`** 恢复联网，离线记录按 FIFO 自动 QoS1 补传并清零待传计数。
   - **LVGL 界面与息屏**：按蓝色 **`PAGE/WAKE`（`P`）** 切换到 `syslog` 倒序日志页，按绿色 **`LOG UP`（`U`）** / 黄色 **`LOG DN`（`D`）** 翻阅；**10 秒无操作** 自动熄屏，按任意键唤醒。

### 3. 方式二：烧录至 ESP32-S3 真实硬件

1. 运行 `idf.py menuconfig`，进入 **`Edge Gateway Configuration`**：
   - 关闭 `Simulate sensor data without RS485 hardware` (`CONFIG_GATEWAY_SIMULATE_SENSOR=n`)，并按实际接线配置 RS485 `TX` / `RX` / `DE` 引脚与波特率。
   - 配置真实 Wi-Fi SSID/密码与 MQTT Broker URI。
2. 烧录并打开串口监视器（将 `COMx` 替换为实际串口，Linux/macOS 为 `/dev/ttyACM0` 或 `/dev/ttyUSB0`）：
   ```powershell
   idf.py -p COMx flash monitor
   ```

### 4. BLE 安全配网与生产安全叠加层构建（可选）

- **NimBLE 配网与 Wi-Fi/BLE 共存构建**（真机部署，保持 Wokwi 默认配置零回归）：
  ```powershell
  $env:SDKCONFIG_DEFAULTS = "sdkconfig.defaults;sdkconfig.defaults.ble"
  idf.py -B build_ble -D SDKCONFIG=build_ble/sdkconfig build
  ```
  - 启用 LE SC-Only（`DISPLAY_ONLY` + `esp_random()` 一次性 6 位 LCD Passkey，无静态 Passkey）、Provisioning + Telemetry/Ops 双自定义 128-bit GATT 服务与两阶段试连回滚；
  - 首次无持久化 `"gw_net"` 启动或长按 `PAGE` 键 3s 打开 `PHYSICAL` 维护窗口允许新配对与 `force_save`/`net_reset`/`ble_unpair_all`；远程 MQTT `ble_adv` 仅打开 `REMOTE` 窗口（允许已绑定设备重连，拒绝新配对）。

- **生产安全叠加层构建**（开启 **MQTTS (`8883`)、HTTPS-only OTA、强制 HMAC-SHA256 指令验签与固件镜像签名校验**，可与 `sdkconfig.defaults.ble` 组合）：
  ```powershell
  # 生成本地测试用签名密钥（严禁将 *.pem / *.key 提交至 Git）
  espsecure.py generate_signing_key --version 2 ota_signing_key.pem

  # 生产构建（如需同时启用 BLE，在末尾追加 ;sdkconfig.defaults.ble）
  $env:SDKCONFIG_DEFAULTS = "sdkconfig.defaults;sdkconfig.defaults.prod"
  idf.py -B build_prod -D SDKCONFIG=build_prod/sdkconfig build
  ```

> 生产指令验签所需的 HMAC-SHA256 密钥须在产线预置到 NVS 命名空间 `"gw_sec"` 的 `"cmd_hmac_key"` 键中。

### 5. 运行宿主机单元测试

无需硬件即可验证 NOR Flash 环形缓存 v3/v2 恢复、Modbus RTU 协议、HMAC-SHA256 防重放鉴权、双通道遥测载荷及分区表一致性：

```powershell
python -m unittest discover -s tests -v
```

---

## MQTT 主题与控制指令

默认配置下的主题约定（均可在 `idf.py menuconfig` 中修改）：

| 用途 | 默认主题 | QoS |
|---|---|---|
| 实时遥测流 | `esp32s3/edge_gateway/telemetry/live` | QoS 0 |
| 历史 / 断网补传 | `esp32s3/edge_gateway/telemetry/history` | QoS 1 |
| 下行控制指令 | `esp32s3/edge_gateway/cmd` | QoS 1 |
| 指令执行回执 | `esp32s3/edge_gateway/cmd_ack` | QoS 1 |

向 `esp32s3/edge_gateway/cmd` 发送 JSON 即可远程控制网关，执行结果将回传至 `cmd_ack`：

| `cmd` | 示例载荷 | 说明 |
|---|---|---|
| `get_status` | `{"req_id":"1","cmd":"get_status"}` | 查询固件版本、分区/OTA 状态、缓存计数、总堆与内部 SRAM/DMA/PSRAM 诊断、BLE/配网态、复位原因、`coredump_valid`/`last_crash` 崩溃摘要与各任务栈水位 |
| `set_interval` | `{"req_id":"2","cmd":"set_interval","value":2000}` | 动态修改采样周期（ms）并持久化至 NVS |
| `set_relay` | `{"req_id":"3","cmd":"set_relay","state":1}` | 通过 Modbus 写入继电器状态 (`0`/`1`) 并持久化至 NVS |
| `factory_reset` | `{"req_id":"4","cmd":"factory_reset"}` | 恢复 NVS `"gw_cfg"` 业务参数默认值（保留 `"gw_net"`、NimBLE 绑定、`boot_id` 与 `"gw_sec"`） |
| `ble_adv` | `{"req_id":"8","cmd":"ble_adv","enable":true,"timeout_s":300}` | 远程开关 BLE `REMOTE` 维护窗口（BLE 来源仅允许 `enable:false`） |
| `ota` | `{"req_id":"5","cmd":"ota","url":"http://.../fw.bin"}` | 触发异步双分区 OTA（默认拦截同版本与降级，配网进行中拒绝 `prov_in_progress`） |
| `rollback` | `{"req_id":"6","cmd":"rollback"}` | 手动回滚至另一有效 OTA 分区并重启 |
| `reboot` | `{"req_id":"7","cmd":"reboot"}` | 等待回执确认并刷盘异步日志后安全软重启 |

---

## 相关文档

- 里程碑设计与任务追踪：[specs/README.md](specs/README.md)
- 双核 FreeRTOS 架构详解：[docs/freertos-dual-core-architecture.md](docs/freertos-dual-core-architecture.md)
- Flash 写入与逻辑删除机制：[docs/flash-storage-write-and-delete.md](docs/flash-storage-write-and-delete.md)
