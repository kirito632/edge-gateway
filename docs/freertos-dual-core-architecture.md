# FreeRTOS 与 ESP32-S3 双核调度架构详解

> 本文面向初次接触嵌入式实时操作系统（RTOS）的开发者，结合本项目的真实代码架构，系统解释 **FreeRTOS 是什么**、**双核调度原理**、**为什么选择双核而非单核或多核**、**Core 1 与 Core 0 的职责划分及可否互换**，以及 **`sensor_poll`、`mqtt_upload`、网络/Flash 补传、队列解耦、看门狗喂狗** 的核心概念与工程必要性。

---

## 1. FreeRTOS 是什么？

### 1.1 为什么单片机需要操作系统？

在最简单的单片机（裸机）开发中，所有逻辑通常写在一个大 `while (1)` 死循环里：

```c
while (1) {
    read_sensor();   // 1. 读传感器
    refresh_screen(); // 2. 刷屏幕
    send_network();   // 3. 发网络数据（可能卡住好几秒！）
}
```

这种写法的致命问题是**阻塞连锁反应**：只要第 3 步“发网络数据”因为信号不好卡住 3 秒，第 1 步采集和第 2 步屏幕刷新（包括按键响应）就会一起卡死 3 秒。

**FreeRTOS（Free Real-Time Operating System，免费实时操作系统）** 就是用来解决这个问题的轻量级嵌入式内核。它把不同功能拆分成一个个独立的 **Task（任务）**，每个任务看起来像在“同时运行”，由内核按优先级和时间片自动切换。

### 1.2 “实时（Real-Time）”是什么意思？

和 Windows / Linux 等通用操作系统不同，RTOS 追求的不是“平均吞吐量最高”，而是**确定性（Deterministic）**：高优先级的紧急事件（例如按键唤醒、传感器定时采样）必须在可预期的极短时间内得到响应，不会被低优先级任务长期拖延。

### 1.3 你只需要先记住的 5 个 FreeRTOS 核心概念

| 概念 | 通俗理解 | 在本项目中的体现 |
| :--- | :--- | :--- |
| **Task（任务）** | 一个独立运行的无限循环函数，拥有自己的栈空间和上下文 | `sensor_poll`、`mqtt_upload`、`ui_ctrl`、LVGL 渲染任务 |
| **Tick（系统节拍）** | 内核的心跳时钟，决定调度精度 | `sdkconfig.defaults` 中配置 `CONFIG_FREERTOS_HZ=1000`，即每 `1ms` 一次节拍 |
| **Priority（优先级）** | 数字越大越重要，高优先级任务就绪时会立刻**抢占**低优先级任务 | `sensor_poll` (5) > `mqtt_upload` (4) > `ui_ctrl` / `lvgl` (3) |
| **Blocking（阻塞/挂起）** | 任务主动调用 `vTaskDelay()` 或等待队列/锁时，会**让出 CPU** 给其他任务，而不是空转耗电 | `sensor_poll` 分片延时、`mqtt_upload` 等待队列数据 |
| **Queue / Mutex（队列与互斥锁）** | 任务之间安全传数据的“传送带”，以及防止多线程同时读写同一资源的“门锁” | `s_telemetry_queue`、`s_cmd_queue`、`s_flash_mutex` |

---

## 2. 双核调度又是什么？

> **先纠正一个常见的编号习惯**：你在问题中提到的“core1 与 core2”，在 ESP32-S3 芯片与 ESP-IDF 代码中编号从 **0** 开始，分别是 **Core 0** 和 **Core 1**（对应 [README.md](file:///d:/works/esp32-s3-edge-gateway/README.md#L7) 中的表述）。

ESP32-S3 内部有两颗主频最高可达 240MHz 的 Xtensa LX7 处理器核心（Core 0 与 Core 1），它们共享同一片内存（SRAM/PSRAM）、Flash 和外设总线。ESP-IDF 对 FreeRTOS 做了 **SMP（对称多处理，Symmetric Multiprocessing）** 扩展：

1. **自由调度**：如果不指定核心，调度器会自动把就绪的任务分配到当前空闲的核心上运行。
2. **核亲和绑定（Pin to Core）**：通过 `xTaskCreatePinnedToCore(..., core_id)`，可以**强制规定**某个任务只能运行在 Core 0 或 Core 1 上，避免任务在两个核心之间来回迁移（减少缓存失效和跨核同步开销）。

在本项目 [main/app_main.c](file:///d:/works/esp32-s3-edge-gateway/main/app_main.c#L571-L572) 和 [components/gateway_ui/gateway_ui.c](file:///d:/works/esp32-s3-edge-gateway/components/gateway_ui/gateway_ui.c#L680-L724) 中，任务明确采用了核绑定：

```text
+-----------------------------------+-----------------------------------+
|              Core 0               |              Core 1               |
|         (通信 / 协议 / 存储)        |         (实时采集 / 本地交互)       |
+-----------------------------------+-----------------------------------+
| - Wi-Fi 驱动 & lwIP TCP/IP 协议栈   | - sensor_poll (优先级 5, 栈 4096)   |
| - esp-mqtt 事件循环                | - lvgl_port 渲染 (优先级 3, 栈 8192)|
| - mqtt_upload (优先级 4, 栈 5120)  | - ui_ctrl 按键/息屏 (优先级 3, 4096)|
| - edge_ota_task (异步 OTA 下载升级) |                                   |
+-----------------------------------+-----------------------------------+
```

---

## 3. 为什么要双核？单核或四核以上不行吗？

### 3.1 为什么不用单核？

如果整个网关只运行在单核上，会面临严重的**资源抢占与卡顿问题**：

- **网络协议栈与射频中断很重**：Wi-Fi 收发、TCP 重传、MQTT 握手与等待服务端 `PUBACK` 确认（可能耗时数百毫秒甚至数秒）会频繁占用 CPU。
- **Flash 擦写会阻塞执行**：NOR Flash 在进行扇区擦除或写入时，需要短暂禁用 Cache（XIP 代码读取会暂停）。
- **后果**：单核模式下，一旦遇到弱网重连、大批量离线补传或 OTA 固件下载，**传感器采样周期就会严重抖动**，**ILI9341 屏幕刷新会掉帧卡顿**，按键甚至按下去几秒才响应。

使用双核后，把重度网络/Flash/OTA 放在 Core 0，把确定性要求高的采集和 UI 放在 Core 1，两者在物理核心层面互不抢占，实现了天然隔离。

### 3.2 为什么不用四核以上？

工业边缘网关的核心诉求是**低成本、低功耗、高可靠、长期无人值守**，而不是高并发算力：

1. **工作负载是 I/O 密集型，而非计算密集型**：网关主要在做串口（RS485）读写、SPI 刷屏、JSON 拼装、Wi-Fi 收发和 Flash 记录，并不需要跑视频编码或大型多路 AI 推理。双核 240MHz 的算力已经绰绰有余。
2. **核心越多，功耗、发热与成本越高**：四核以上芯片（如 Cortex-A 系列）往往需要复杂供电、更大散热空间、外挂 eMMC/DDR，BOM 成本和功耗成倍上升，不适合紧凑型低功耗物联网网关。
3. **软件复杂度与锁竞争增加**：核心越多，多核之间的缓存一致性维护、总线争抢、互斥锁等待成本反而越高，对小内存 MCU 而言得不偿失。

因此，**双核 MCU 是物联网边缘网关“实时控制 + 联网通信”性价比和可靠性的黄金平衡点**。

---

## 4. 职责分配原理：可以互换 Core 0 和 Core 1 吗？

### 4.1 为什么这样分配？

1. **顺应 ESP-IDF 的默认底层布局**：
   ESP-IDF 默认将 **Wi-Fi 驱动、lwIP TCP/IP 协议栈、`esp-mqtt` 后台任务、系统定时器** 绑定在 **Core 0**（历史上称为 PRO_CPU，Protocol CPU）。
   把 `mqtt_upload` 和 `edge_ota_task` 也放在 **Core 0**，它们调用网络接口、收发 TCP/MQTT 数据时就不需要频繁跨核通知 Core 0，减少了核间中断与上下文切换开销。
2. **给 Core 1 留出“干净”的实时环境**：
   **Core 1**（APP_CPU，Application CPU）没有 Wi-Fi 射频中断和协议栈的突发干扰，时间片非常稳定。因此最适合运行：
   - `sensor_poll`：按固定周期采集 Modbus/模拟传感器数据；
   - `lvgl_port` & `ui_ctrl`：SPI DMA 刷屏、秒级倒计时刷新、按键即时唤醒与翻页浏览日志。

### 4.2 可以把 Core 0 和 Core 1 的职责互换吗？

- **技术上可行，但工程上不推荐**。
  ESP32-S3 的两个核是对称的，队列（`xQueueSend`/`xQueueReceive`）和互斥锁（`s_flash_mutex`）本身也是跨核线程安全的。如果你把 [main/app_main.c](file:///d:/works/esp32-s3-edge-gateway/main/app_main.c#L571-L572) 中的核号 `1` 和 `0` 对调，再把 `lvgl_cfg.task_affinity` 和 `ui_ctrl` 改为 `0`，程序依然能编译和运行。
- **互换后的弊端**：
  - `sensor_poll` 和 LVGL 界面会直接和 Wi-Fi 中断、TCP/IP 协议栈在 **Core 0** 上打架，网络一波动，屏幕就可能掉帧、采样周期就会漂移；
  - `mqtt_upload` 跑到 **Core 1** 后，每次网络收发都要跨核访问 Core 0 的协议栈，白白增加跨核调度成本。

---

## 5. 五大核心机制逐一拆解

### 5.1 `sensor_poll`（传感器周期采集）

- **是什么**：运行在 Core 1 的高优先级任务（`sensor_poll_task`，优先级 5），负责周期性调用 `modbus_poll_all(&telemetry)` 获取温度、湿度、光照及继电器状态（支持真实 RS485 Modbus RTU 通信，或在无硬件时通过 `SIMULATE_SENSOR` 生成模拟数据）。
- **为什么需要切片延时**：
  在 [main/app_main.c](file:///d:/works/esp32-s3-edge-gateway/main/app_main.c#L395-L403) 中，采集间隔 `s_poll_interval_ms`（可通过云端指令动态调整）并不是一次 `vTaskDelay(s_poll_interval_ms)` 睡死，而是拆成 **每次最多 500ms 的小切片**。原因有两个：
  1. 云端改小采集间隔后，能更快响应生效；
  2. 即使采集间隔设得很长（例如几十秒），也能在每个 500ms 切片内及时喂看门狗，不会超时复位。

### 5.2 `mqtt_upload`（遥测上云与指令闭环）

- **是什么**：运行在 Core 0 的任务（`mqtt_upload_task`，优先级 4），负责把采集到的遥测数据打包成 JSON（`{"temp":...,"humi":...,"light":...,"relay":...,"ts":...}`），通过 MQTT 协议发送到云端 Broker，同时消费云端下发的控制指令（如修改采集间隔 `set_interval`、开关继电器 `set_relay`、查询状态 `get_status`、发起升级 `ota`、重启 `reboot` 等）并回传 `cmd_ack`。
- **为什么需要 QoS1 同步确认**：
  本项目调用 `net_mqtt_publish_qos1_sync()` 发送消息并等待 Broker 返回 `PUBACK` 确认（At-Least-Once，至少送达一次）。只有拿到 `PUBACK`，才认为云端真正收到了这条数据，避免“发出去就丢在半路”的假成功。

### 5.3 网络 / Flash 补传（断网缓存与断点续传）

- **是什么**：当 Wi-Fi 断开、MQTT 断连或 `PUBACK` 超时失败时，系统不会把当前传感器数据丢掉，而是将其写入片内 NOR Flash 的自定义 `cache` 分区（1MB 环形队列，单条 128 字节固定槽位，带 CRC32 校验）；当网络恢复后，`mqtt_upload` 会自动把历史缓存按顺序补传到云端。
- **为什么需要它**：
  - 工业现场无线信号波动是常态，不能因为断网几分钟就丢失关键生产/环境数据；
  - 断网数据不能只存在内存（RAM）里，因为 RAM 容量小且设备一旦掉电重启数据就全没了，必须落盘到非易失的 Flash 中。
- **工程上的两个关键保护设计**（见 [main/app_main.c](file:///d:/works/esp32-s3-edge-gateway/main/app_main.c#L441-L464)）：
  1. **每周期限流补传最多 5 条**：恢复联网后，如果一次性把几千条缓存全发出去，会瞬间打满带宽、阻塞最新实时数据上报，甚至触发看门狗超时。因此每次循环最多补传 5 条，平滑消化积压。
  2. **先 `PUBACK` 再逻辑删除**：补传时先用 `edge_cache_peek()` 读出最老的一条，**只有收到 Broker 的 `PUBACK` 后**，才调用 `edge_cache_ack()` 把该槽位标记为已消费（利用 NOR Flash `1 -> 0` 位清零 `0x5A5AA5A6 -> 0x5A5AA500`，避免频繁整扇区擦除损耗 Flash 寿命）。

### 5.4 队列解耦（Queue Decoupling）

- **是什么**：让“生产数据的任务”和“发送/处理数据的任务”不直接互相调用，而是通过 FreeRTOS 队列中转数据。
- **为什么需要它**：
  假设没有队列，`sensor_poll` 采集完直接调用网络发送函数，一旦断网重试耗时 5 秒，Core 1 的采样和界面刷新也会跟着卡死 5 秒——这就是**强耦合**的灾难。
- **本项目中的两根解耦队列**（见 [main/app_main.c](file:///d:/works/esp32-s3-edge-gateway/main/app_main.c#L554-L558)）：
  1. **`s_telemetry_queue`（长度 = 1）**：
     - `sensor_poll` 用 `xQueueOverwrite()` 往里覆盖写入**最新一条**遥测数据，永远不会阻塞等待。
     - `mqtt_upload` 用 `xQueueReceive(..., pdMS_TO_TICKS(200))` 取出数据去上报或存 Flash。
  2. **`s_cmd_queue`（长度 = 4）**：
     - 当云端下发 MQTT 指令时，`esp-mqtt` 的事件回调 `on_mqtt_cmd()` 只做一件事：用 `xQueueSend(..., 0)` 把原始 JSON 塞进 `s_cmd_queue` 就立刻返回，**不在 MQTT 底层回调里做耗时操作（如写 NVS、操作 Modbus 或触发 OTA）**。
     - 真正的指令解析与执行由 `mqtt_upload_task` 在自己的主循环里通过 `process_pending_commands()` 顺序处理。

### 5.5 看门狗喂狗（TWDT，Task Watchdog Timer）

- **是什么**：硬件定时器级别的“防死机安全绳”。只要任务正常运行，就会定期向看门狗发送一个“我还活着”的信号，这个动作俗称**喂狗**（`esp_task_wdt_reset()`）。
- **为什么需要它**：
  嵌入式网关通常部署在无人值守的机柜或现场，万一某个任务因为未知 Bug 陷入死循环、死锁，或者卡死在某个外部硬件总线里，设备就会彻底“假死”。有了看门狗，一旦超过设定时间没收到某个受监控任务的喂狗信号，硬件就会强制重启系统让设备自愈。
- **在本项目中的实现**：
  - 在 `sdkconfig.defaults` 中启用了任务看门狗（`CONFIG_ESP_TASK_WDT_EN=y`），超时时间为 **20 秒**（`CONFIG_ESP_TASK_WDT_TIMEOUT_S=20`）。
  - `sensor_poll_task` 和 `mqtt_upload_task` 在启动时都通过 `esp_task_wdt_add(NULL)` 把自己注册到看门狗监控名单中。
  - 两个任务在各自的主循环、分片延时循环以及离线补传循环中都会定期调用 `esp_task_wdt_reset()` 喂狗。
  - 此外，在 **OTA 升级后的新固件自检期（`PENDING_VERIFY`）**，系统还会结合双核任务心跳（`s_sensor_task_alive && s_mqtt_task_alive`）与 Wi-Fi 就绪状态来确认新固件是否健康；如果超时或看门狗触发重启，Bootloader 会自动**回滚**到上一个可用版本，防止升级变砖。

---

## 6. 系统全景协同流程图

下面这张图把前面提到的所有角色串联在一起，展示它们如何通过“双核 + 双队列 + Flash + 看门狗”协同工作：

```mermaid
flowchart LR
    subgraph Core1["Core 1（实时采集与本地交互）"]
        SP["sensor_poll_task<br/>优先级 5 / 500ms 切片喂狗"]
        LVGL["lvgl_port & ui_ctrl<br/>优先级 3 / 刷屏与按键息屏"]
        SP -->|push_ui_snapshot| LVGL
    end

    TQ[["s_telemetry_queue<br/>长度 1 (xQueueOverwrite)"]]
    CQ[["s_cmd_queue<br/>长度 4 (xQueueSend)"]]

    subgraph Core0["Core 0（网络通信与持久化）"]
        MU["mqtt_upload_task<br/>优先级 4 / 主循环喂狗"]
        NET["Wi-Fi / lwIP / esp-mqtt<br/>协议栈与回调"]
        OTA["edge_ota_task<br/>异步固件升级"]
        MU <-->|QoS1 PUBACK| NET
        NET -->|on_mqtt_cmd| CQ
        MU -->|异步触发| OTA
    end

    FLASH[("NOR Flash<br/>cache 环形缓存 / syslog / NVS")]
    WDT(("TWDT 硬件看门狗<br/>超时 20s"))

    SP -->|写入最新遥测| TQ
    TQ -->|200ms 超时读取| MU
    CQ -->|process_pending_commands| MU

    MU -->|断网写入 / 联网每周期最多补传 5 条| FLASH
    SP -.->|定期喂狗| WDT
    MU -.->|定期喂狗| WDT
```

---

## 7. 进一步阅读源码的入口

如果你想对照代码加深理解，建议按以下顺序阅读：

1. 任务创建、队列解耦与看门狗主循环：[main/app_main.c](file:///d:/works/esp32-s3-edge-gateway/main/app_main.c)
2. 屏幕驱动、`lvgl_port` 核绑定与按键控制：[components/gateway_ui/gateway_ui.c](file:///d:/works/esp32-s3-edge-gateway/components/gateway_ui/gateway_ui.c)
3. 片内 Flash 环形缓存与位清零逻辑删除：[components/edge_storage/edge_storage.c](file:///d:/works/esp32-s3-edge-gateway/components/edge_storage/edge_storage.c)
4. 看门狗超时与 FreeRTOS 节拍配置：[sdkconfig.defaults](file:///d:/works/esp32-s3-edge-gateway/sdkconfig.defaults)
