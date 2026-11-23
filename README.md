# ESP32-S3 Industrial Edge Gateway

基于 **ESP32-S3 + ESP-IDF v5.4 + FreeRTOS + LVGL** 的工业物联网边缘网关，支持 **Wokwi 无硬件全链路仿真** 与真实硬件部署。涵盖 Modbus RTU (RS485) / 模拟采集、片内 Flash 断网环形缓存与 CRC32 校验、MQTT 自动重连与分批补传、硬件任务看门狗 (TWDT) 及 ILI9341 2.8 寸 SPI LVGL 图形界面。

## 目录结构

- `main/app_main.c`: FreeRTOS 双核调度（Core 1：`sensor_poll` 与 UI 控制；Core 0：`mqtt_upload` 与网络/Flash 补传）、队列解耦与看门狗喂狗
- `components/modbus_rtu/`: 查表法 CRC16 校验、UART RS485 收发与 `SIMULATE_SENSOR` 无硬件模拟传感器数据生成
- `components/edge_storage/`: 基于自定义 Flash 分区 (`cache` / `syslog`) + FreeRTOS 互斥锁的线程安全环形缓存、NOR Flash 位清零逻辑删除及 `syslog` 倒序日志读取
- `components/net_mqtt/`: Wi-Fi STA 自动重连（兼容 Wokwi `Wokwi-GUEST` 开放网络）、`esp-mqtt` 客户端及模拟断网/重连控制
- `components/gateway_ui/`: `lvgl` + `esp_lvgl_port` + `esp_lcd_ili9341` 驱动，提供实时数据主界面、`syslog` 倒序浏览页与 10 秒空闲自动息屏
- `wokwi.toml` / `diagram.json`: Wokwi 仿真工程配置（ESP32-S3 + ILI9341 2.8" SPI 屏 + 模拟断网拨动开关 + 翻页/滚屏按键）
- `partitions.csv`: 自定义 8MB Flash 分区表（含 1MB `cache` 与 1MB `syslog` 分区）

## 快速编译与 Wokwi 仿真

```powershell
# 1. 激活 ESP-IDF 5.4 环境
& "D:\Espressif\Initialize-Idf.ps1" -IdfId "esp-idf-026144417527726e07127a3d7f52a84c"

# 2. （可选）修改 Wi-Fi / MQTT / SIMULATE_SENSOR / 引脚配置
idf.py menuconfig

# 3. 编译固件（默认已启用 SIMULATE_SENSOR 与 Wokwi-GUEST）
idf.py build
```

### 在 Wokwi 中运行与验证

1. 在 VS Code 中打开 `diagram.json`，点击绿色 **Start Simulation** 运行按钮。
2. **阶段 1 全链路验证（Serial Monitor + 拨动开关）**：
   - 启动后观察串口日志：`sensor_poll_task` 运行在 **Core 1**，`mqtt_upload_task` 运行在 **Core 0**。
   - 自动连接虚拟 Wi-Fi `Wokwi-GUEST` 与 MQTT Broker (`broker.emqx.io`)，每秒模拟采集温湿度与光照并上报。
   - 点击画布下方的 **拨动开关 (`sw_net`, GPIO 4)** 切至右侧模拟断网：串口与屏幕显示 `SIM OFF`，遥测数据写入 Flash `cache` 环形分区（`Cache` 计数递增）。
   - 将开关拨回左侧恢复联网：Wi-Fi 与 MQTT 自动重连，按 **每周期最多 5 条** 分批补传离线缓存并执行 NOR Flash 位清零逻辑删除。
3. **阶段 2 LVGL 界面验证（ILI9341 + 按键）**：
   - 默认显示 **实时数据主界面**（温度/湿度/光照数值与进度条、网络状态徽章、Flash 缓存/上报/补传计数、IP 与息屏倒计时）。
   - 按蓝色 **`PAGE/WAKE` 键（快捷键 `P`，GPIO 5）**：切换到 **`syslog` 分区日志倒序浏览页**（最新日志置顶，实时从 Flash `syslog` 分区倒序读取）。
   - 按绿色 **`LOG UP`（`U`，GPIO 6）** / 黄色 **`LOG DN`（`D`，GPIO 7）**：向上/向下滚动浏览历史日志。
   - **10 秒无按键操作**：自动进入息屏状态（黑屏 + 关闭 ILI9341 显示输出与背光 GPIO）；按任意键立即唤醒并恢复界面。
