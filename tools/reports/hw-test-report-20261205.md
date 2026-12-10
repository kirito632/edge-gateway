# ESP32-S3 Edge Gateway 真机全链路硬件测试记录报告

- **测试日期**：2026-12-05
- **固件版本**：`eec872a-dirty`（ESP-IDF `v5.4.4`，`v1.3` 并发隔离与控制面低延迟基线）
- **测试环境**：真机实测（ESP32-S3 N16R8 + 物理 USB-RS485 ↔ RS485-TTL 闭环 + 手机热点 Wi-Fi + 公网 EMQX Broker + 本机 HTTP OTA 服务器）

---

## 1. 硬件与测试环境清单

| 项目 | 实测参数 |
|---|---|
| 主控芯片 | `ESP32-S3 (QFN56) rev v0.2`，双核 `160 MHz`，晶振 `40 MHz` |
| MAC 地址 | `8c:45:98:80:de:2c` |
| Flash / PSRAM | 板载 `16 MB` Quad Flash（按 8MB 分区表镜像运行）+ `8 MB` Octal PSRAM (`80 MHz`，上电自检通过，可用堆约 `8.06 MB`) |
| 串口分配 | `COM6` (CH340)：ESP32-S3 烧录与日志控制台（`115200 bps`）；`COM5` (CH340)：USB 转 RS485 从站模拟器（`9600 bps, 8N1`） |
| RS485 硬件接线 | ESP32-S3 `GPIO18` ↔ RS485-TTL `TXD`、`GPIO17` ↔ RS485-TTL `RXD`（自动流向模块 `DE=-1`，固件临时覆盖配置 `TX=18, RX=17` 匹配直连丝印） |
| 网络拓扑 | 手机热点 SSID=`test`（密码已脱敏），ESP32-S3 IP=`10.227.189.243`（RSSI `-26 dBm`），测试主机 IP=`10.227.189.135` |
| MQTT Broker | `mqtt://broker.emqx.io:1883`（Dev 模式未开 HMAC 强制鉴权） |
| 本地 OTA 服务 | `http://10.227.189.135:8090/esp32_s3_edge_gateway.bin` |

> **说明**：本次真机测试配置写入于 `.gitignore` 忽略目录 `build/hw_test.defaults`，未修改任何受 Git 跟踪的固件源码或默认配置文件，且未将 Wi-Fi 凭据写入仓库。

---

## 2. 测试项总览矩阵

| 编号 | 测试模块 | 结论 | 核心量化结果 |
|---|---|---|---|
| T1 | 宿主机 C/Python 单测与真机编译 | **PASS**（含 1 项仓库既有状态告警） | C 宿主机套件全绿；真机镜像 `1,505,872 B`（`ota_0` 剩余 `43%`） |
| T2 | 真机烧录、冷启动与 NOR Flash 恢复 | **PASS** | 8MB Octal PSRAM 通过；8 分区完整挂载；冷启动自动恢复 `1249` 条缓存与 `3593` 条 Syslog；Wi-Fi `0.2s` 建链、SNTP 授时成功 |
| T3 | 物理 RS485 Modbus RTU 轮询与离线退避 | **PASS** | `56` 帧 `0` CRC 错误；从站 2 断线 5 次后精准进入 `3.00s (skip=2) → 5.00s (skip=4) → 8.99s (skip=8)` 退避，复线后立刻恢复 `1.00s` 周期（`q: 3→1→3`），从站 1 全程无阻塞 |
| T4 | MQTT 下行控制、物理 RS485 继电器与软重启 | **PASS** | `get_status`、`set_interval (500/1000)`、`set_relay (1/0)` 触发物理 RS485 `FC06` 写入并回显确认；`reboot` 同步 PUBACK 后重启（`boot_id 7→8`, `reset_reason=sw`） |
| T5 | MQTT 稳态、控制面突发压测与边界防护 | **PASS** | `steady (1000ms)` `live` 缺口 `0`、`P50=1001.0ms / MaxJitter=20.0ms`；`cmd_burst` 零重启、零 TWDT、`heap_delta=996 B`；非法 `200ms` 正确拒绝 `interval_out_of_range` |
| T6 | 双分区 HTTP OTA 升级、自检确认与远程回滚 | **PASS** | `11.43s` 下载 `1.5 MB`（`~131.7 KB/s`）；`ota_0 → ota_1 (pending_verify) → 4.8s 自检通过 VALID → rollback 同步 PUBACK → 回滚至 ota_0` 全闭环 |
| T7 | 物理屏幕视觉与四键交互 / 生产 MQTTS+HMAC | **N/A（未测）** | 本次未接 ILI9341 实体屏与按键（固件侧 LVGL 任务与 10s 息屏逻辑已确认无报错运行） |

---

## 3. 详细测试过程与实测证据

### T1. 宿主机单元测试与真机固件编译

- **宿主机测试**：
  - `python -m unittest discover -s tests -v`：30 项业务 Python 单测全部通过。
  - `tests.test_c_host_suite`（在纯 ASCII 临时目录 `build/tmp_test` 下运行以规避 Windows 中文用户名路径下的 MinGW 编码问题）：**PASS**（真实编译运行 `edge_storage`、`edge_syslog`、`edge_cache_v3_codec`、`modbus_rtu` 与 `net_mqtt_puback_ring`）。
  - 既有仓库状态提示：`test_specs_and_skills_active_spec_exists` 报告 `specs/v1.3/tasks.md` 顶部状态已标记为 `Completed (Frozen)` 而 `specs/README.md` 仍指向 `v1.3`，属仓库既有文档状态，与固件功能无关。
- **真机固件编译**（`CONFIG_GATEWAY_SIMULATE_SENSOR=n`，`TX=18, RX=17`）：
  - `bootloader.bin`：`0x5220` B（剩余 `36%`）
  - `esp32_s3_edge_gateway.bin`：`0x16fa50` B（`1,505,872` B，`2.5 MB` OTA 槽位剩余 `43%`）

---

### T2. 真机烧录、冷启动体检与 NOR Flash 恢复

- **烧录结果**：`esptool.py` 通过 `COM6` @ `460800 bps` 写入 `bootloader` / `partition_table` / `ota_data_initial` / `app`，SHA256 校验全部通过，RTS 自动复位正常。
- **关键启动日志核验**：
  - `esp_psram: Found 8MB PSRAM device (Speed: 80MHz)` + `SPI SRAM memory test OK` + `Adding pool of 8192K of PSRAM memory to heap allocator`
  - 分区表严格对齐 `partitions.csv`：`ota_0 @ 0x20000 (2.5MB)`、`ota_1 @ 0x2a0000 (2.5MB)`、`cache @ 0x520000 (1MB)`、`syslog @ 0x620000 (1MB)`、`coredump @ 0x720000 (64KB)`
  - NOR Flash 冷启动恢复：`edge_storage: Storage ready: boot_id=4 cache(w=92704, r=52736, pending=1249, next_seq=2898) syslog(w=229952, cnt=3593)`（后续为便于干净压测，使用 `esptool erase_region 0x520000 0x100000` 清空了历史残留缓存）
  - 联网与授时：`Wi-Fi connected with test (rssi: -26)` → `Got IP: 10.227.189.243` → `MQTT connected to mqtt://broker.emqx.io:1883` → `SNTP time synchronized`
  - UI 与任务分布：`cmd_task` / `mqtt_live` / `mqtt_upload` 运行于 Core 0，`sensor_poll` / LVGL 运行于 Core 1；无按键操作 10s 后正常触发 `gateway_ui: Idle 10s reached -> screen sleep`。

---

### T3. 物理 RS485 Modbus RTU 实测与离线退避验证

在 `COM5` 运行双从站 Modbus RTU 模拟器（`9600 bps, 8N1`）：
- **从站 `0x01`**（`FC03 reg=0x0001 cnt=2` 温湿度；`FC06 reg=0x0010` 继电器）：全程在线。
- **从站 `0x02`**（`FC03 reg=0x0002 cnt=2` 光照 Lux）：`0~12s` 在线，`12~30s` 模拟物理掉线（静默不回包），`30~38s` 恢复在线。

**汇总数据**：
- 累计接收 `456 B` / **`56` 个有效 Modbus RTU 帧**，**`0` 个 CRC 错误**。
- 从站 `0x01`：累计 `35` 次轮询与响应，全程保持 `1.00s` 稳定周期（`3.015s, 4.015s, ..., 37.000s`），未被从站 2 掉线拖慢。
- 从站 `0x02` 退避与恢复实测时间线：

| 阶段 | 时间点 (`s`) | 间隔 (`s`) | 行为与质量掩码 `q` |
|---|---|---|---|
| 正常在线 | `3.22 ~ 11.20`（9 次） | `~1.00 s` | 正常采到 `Lux=520~529`，`q=3`（双从站在线） |
| 刚掉线（阈值计数 `err_cnt=1..5`） | `12.20, 13.20, 14.20, 15.20, 16.22` | `~1.00 s` | 连续 5 次超时后触发离线判定，`q` 降为 `1`（仅从站 1 在线） |
| 指数退避 #1（`skip=2`） | `19.22` | **`+3.00 s`** | 跳过 2 轮轮询及对应 `50ms` 延迟，到期探测仍失败 |
| 指数退避 #2（`skip=4`） | `24.22` | **`+5.00 s`** | 退避翻倍，跳过 4 轮 |
| 指数退避 #3（`skip=8`）+ 恢复 | `33.20` | **`+8.99 s`** | `30s` 时从站 2 恢复，到期探测立刻成功，`q` 立即恢复为 `3`（`Lux=530`） |
| 恢复稳态 | `34.20, 35.20, 36.23, 37.20` | **`~1.00 s`** | 退避状态清零，即刻回归正常 `1.00s` 轮询 |

---

### T4. MQTT 下行控制、物理 RS485 继电器（FC06）与软重启校验

| 指令 | 实测回执 / 物理层证据 | 结论 |
|---|---|---|
| `get_status` | `ok=true`, `fw_ver=eec872a-dirty`, `partition=ota_0`, `boot_id=7`, `free_heap=8449112 B`, `time_synced=true`, 6 项 `stack_hwm` 字段完整（含 `cmd_task=2576 B`） | **PASS** |
| `set_interval (500)` → `(1000)` | 均返回 `ok=true`；RS485 实测轮询间隔同步切至 `~500ms`（`10.00s → 10.48s`）并恢复 `1000ms` | **PASS** |
| `set_relay (1)` | `COM5` 实收 `[13.33s] S1 FC06 RELAY=1 -> ECHO OK`；MQTT 回执 `ok=true, state=1` | **PASS** |
| `set_relay (0)` | `COM5` 实收 `[20.27s] S1 FC06 RELAY=0 -> ECHO OK`；MQTT 回执 `ok=true, state=0` | **PASS** |
| `reboot` | 先收到同步 QoS1 回执 `ok=true` 后设备重启；重启后 `get_status` 确认 `boot_id: 7 → 8`、`reset_reason: "sw"`、NVS 配置保留 `interval_ms=1000, relay=0` | **PASS** |

---

### T5. MQTT 稳态、控制面突发压测与边界防护

使用 [wokwi_stress_bench.py](../wokwi_stress_bench.py) 以 `--env hw` 对真机执行压测（期间物理 RS485 双从站保持 9600bps 实时轮询）：

#### 5.1 稳态采样实时性与资源水位基线 (`steady`, `1000ms`, `20.05s`)

| 指标 | 真机实测值 | 说明 |
|---|---|---|
| 实时通道 (`live` QoS0) | `22` 条 (`1.097 msg/s`) | 缺口 **`0`** / 乱序 **`0`** |
| 历史通道 (`history` QoS1) | `15` 条 | 缺口 **`0`** / 重复 `4`（手机热点连公网 Broker 偶发 PUBACK 超时触发 At-Least-Once 重传，属预期行为） |
| 设备采样周期 (P50 / P95 / P99 / Max) | `1001.0` / `1017.0` / `1019.4` / `1020.0 ms` | 最大绝对抖动 **`20.0 ms`**（含物理 9600bps 双从站 RS485 轮询） |
| 堆内存 (`free_heap` / `min_free_heap`) | `8,448,860 B` / `8,441,608 B` | PSRAM 正常生效，余量充裕 |
| 任务栈高水位余量 (`stack_hwm`) | `sensor_poll=2012 B`, `mqtt_live=1208 B`, `mqtt_upload=2544 B`, `cmd_task=2576 B`, `syslog_wr=1744 B`, `ui_ctrl=1556 B` | 全部任务余量均 `> 1.2 KB`，无栈溢出风险 |

#### 5.2 下行控制面抗冲击压测 (`cmd_burst`, `24` 条混合指令 @ `6.0 msg/s`)

| 指标 | 真机实测值 | 说明 |
|---|---|---|
| 回执送达率 / 丢弃 | `21/24` (`87.5%`) / `3`（合法成功 `8`、业务拒绝 `10`、畸形拒绝 `3`） | 冲击期间物理 RS485 `FC06` 继电器读写与 `FC03` 轮询并发执行零冲突 |
| 指令回执 RTT (P50 / P95 / P99 / Max) | `4304.5` / `6632.9` / `6813.8` / `6859.0 ms` | 主要受**手机热点 → 公网 `broker.emqx.io` 广域网延迟**（单次 `get_status` 基准 RTT 即 `1.8~4.7s`）主导 |
| 冲击期间 Core 1 采样抖动 | `P99 = 1109.3 ms` / `MaxJitter = 128.0 ms` | `set_relay` 抢占 RS485 互斥锁期间双核隔离正常、零死锁 |
| 稳定性（意外重启 / 堆内存变化） | 重启=`False` / `heap_delta = 996 B` | **零 TWDT 复位**、无内存泄漏 |

#### 5.3 采样周期下界防护校验
- 尝试下发 `--interval-ms 200` 时，设备准确返回 `{"req_id":"set_iv_198","cmd":"set_interval","ok":false,"err":"interval_out_of_range"}`，守住 `GW_CFG_POLL_INTERVAL_MIN_MS = 500ms` 参数边界。

---

### T6. 双分区本地 HTTP OTA 升级、自检确认与远程回滚

通过本机 HTTP 服务器（`http://10.227.189.135:8090/esp32_s3_edge_gateway.bin`）发起完整双分区 OTA 与回滚闭环：

| 阶段 | 串口 / MQTT 实测记录 | 耗时 / 状态 |
|---|---|---|
| 1. 下发升级指令 | `{"req_id":"hw-ota-1","cmd":"ota","url":"http://10.227.189.135:8090/esp32_s3_edge_gateway.bin","force":true}` → ACK `status="started", target_partition="ota_1"` | 立即异步启动（不阻塞 Core 0/1） |
| 2. HTTP 流式下载与刷写 | `GET /esp32_s3_edge_gateway.bin 200`；`10% → 100% (1,505,872 / 1,505,872 bytes)` 写入 `ota_1` | **`11.43 s`**（约 `131.7 KB/s`），零 TWDT 告警 |
| 3. 重启进入新分区 | 收到 `ota_result (ok=true, status="rebooting")`；Bootloader `Loaded app from partition at offset 0x2a0000` (`ota_1`) | `boot_id: 8 → 9`，`OTA state: pending_verify`，`Rollback: available` |
| 4. 四任务 + 网络自检确认 | `I (4842) edge_ota: Self-test passed: marked 'ota_1' VALID (rollback cancelled)` | 启动后仅 **`4.8 s`** 自动通过自检；`get_status` 确认 `partition="ota_1", ota_state="valid", rollback_possible=true` |
| 5. 远程触发回滚 | 下发 `{"req_id":"hw-rollback-1","cmd":"rollback"}` → 同步 PUBACK 确认 `CMD ACK PUBACK OK (sync)` (`2141 ms`) 后执行 `esp_ota_ops: Rollback to previously worked partition` | 同步回执先落袋再重启 |
| 6. 回滚恢复验证 | Bootloader `Loaded app from partition at offset 0x20000` (`ota_0`)；`get_status` 确认 `partition="ota_0", ota_state="valid", rollback_possible=false, boot_id=10, reset_reason="sw"` | 全闭环通过 |

---

## 4. 发现的问题与后续优化建议

1. **公网 Broker 抖动影响控制面 RTT 基准**：本次经手机热点直连公网 `broker.emqx.io:1883`，实测单次 MQTT 往返波动在 `1.8s ~ 4.7s`，且出现过 1 次 `No PING_RESP, disconnected` 瞬断（设备 4.2s 自动重连并恢复订阅）。如需精准复现低毫秒级控制面 RTT 压测，建议后续在本机或局域网部署本地 Mosquitto/EMQX Broker。
2. **RS485-TTL 丝印直连/交叉差异**：本次使用的自动流向模块 `TXD/RXD` 为“接 MCU 同名引脚”直连标注；若后续固定使用该接线（`GPIO18→TXD, GPIO17→RXD`），可按需在 `menuconfig` 调整 `CONFIG_GATEWAY_RS485_TX_PIN`/`RX_PIN` 或物理对调两根杜邦线即可与仓库默认 `TX=17, RX=18` 一致。
3. **未覆盖的物理外设与生产安全项**（后续有条件时可补测）：
   - 接入 ILI9341 实体屏与 4 个微动按键，肉眼核验显示方向、Syslog 倒序翻页与 10s 息屏唤醒；
   - 通过物理 `NET` 键或断开手机热点 30s，使用 `--mode backfill` 测真机 Flash 批量补传吞吐；
   - 刷写 `sdkconfig.defaults.prod` 验证 MQTTS (8883) + NVS `gw_sec` HMAC-SHA256 强制鉴权 + 签名固件校验。
