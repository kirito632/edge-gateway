# 实现双通道遥测架构（实时 QoS0 + 历史持久化 FIFO）

- **日期**：2026-11-29
- **类型**：`feature`
- **关联任务**：`.ai-tasks/20261129-dual-channel-telemetry/task.md`
- **涉及模块/文件**：`main/app_main.c`、`main/Kconfig.projbuild`、`sdkconfig.defaults`、`components/edge_storage/edge_storage.c`、`components/edge_storage/include/edge_storage.h`、`components/net_mqtt/net_mqtt.c`、`components/net_mqtt/include/net_mqtt.h`、`ai-workflow/STATES.md`、`tests/test_dual_channel_payload.py`
- **标签**：`#mqtt` `#dual-channel` `#flash-fifo` `#freertos`

## 1. 问题 / 需求背景
- **现象或目标**：将原单 Topic 混发遥测（每轮补传 5 条旧数据穿插 1 条新数据）重构为“实时状态通道（Latest-Wins）+ 历史事件通道（Persistent FIFO）”双通道架构，并为每条遥测补充 `boot_id` 与单调 `seq`。
- **为何判定为问题 / 必要性**：原方案在断网恢复补传期会将历史与实时数据混发到同一 Topic 导致乱序，且 JSON 仅含重启归零的 `ts`（无 `boot_id`/`seq`），云端无法跨重启去重与还原时间线；同时 `s_telemetry_queue` 深度为 1 且采用 `xQueueOverwrite`，在同步 PUBACK 补传阻塞期间会静默覆盖丢失新采样。

## 2. 现状与约束分析
- **排查链路**：代码审查定位 `main/app_main.c::sensor_poll_task`、`mqtt_upload_task` 与 `components/net_mqtt/net_mqtt.c::net_mqtt_publish_qos1_sync`，并核对 `components/edge_storage/edge_storage.c` 中 `cache_entry_t`（128B 槽位，108B payload）及 `edge_config_reset` 的 NVS 擦除范围。
- **核心瓶颈与约束**：
  1. `s_pub_mutex` 串行化所有同步 QoS1 发送，实时与历史无法共用同步等待路径；
  2. `edge_config_reset` 对 `"gw_cfg"` 执行 `nvs_erase_all()`，`boot_id` 必须隔离到独立命名空间防止被 `factory_reset` 清零；
  3. 需保持 `cache_entry_t` 128B 槽位布局不变以兼容历史 Flash 数据与既有单测。

## 3. 解决方案与设计依据
- **核心改动思路**：
  1. **持久化 `boot_id` 与同源 `seq`**：在 `edge_storage.c::init_persistent_boot_id` 中以独立 NVS 命名空间 `"gw_sys"` 存储并在每次上电自增 `boot_id`，暴露 `edge_storage_get_boot_id()`；`sensor_poll_task` 为每次采样生成同源 `(boot_id, seq)` 并写入统一 JSON（极值 97B < 107B 载荷上限）。
  2. **Topic 拆分**：在 `Kconfig.projbuild` / `sdkconfig.defaults` 将遥测拆分为 `CONFIG_GATEWAY_MQTT_LIVE_TOPIC`（`.../telemetry/live`）与 `CONFIG_GATEWAY_MQTT_HISTORY_TOPIC`（`.../telemetry/history`）。
  3. **历史通道严格 FIFO**：新增深度 16 的 `s_history_queue`；`mqtt_upload_task` 在线且 `cache` 为空时直发 `history` Topic（QoS1 同步 PUBACK，失败回退 Flash）；断网或 `cache` 非空（追平期）时新采样统一入 Flash 队尾，补传仅 PUBACK 后 `edge_cache_ack()`，单条间隔由 `100ms` 降至 `10ms`。
  4. **实时通道解耦**：在 `net_mqtt.c` 新增绕开 `s_pub_mutex` 的非阻塞 `net_mqtt_publish_qos0()`；Core 0 新增 `mqtt_live_task`（栈 3584B，接入 TWDT），消费长度 1 的 `s_live_queue` 直发 `live` Topic，不写 Flash。
- **设计依据**：按分布式系统语义分离实时状态（Latest-Wins）与历史事件（Persistent FIFO），同时满足 `AGENTS.md` 不变量 #1（双核/TWDT）、#2（128B 环形缓存 v2）、#3（NVS 磨损保护）与 #4（QoS1 PUBACK 后才 `ack`）。
- **备选方案与取舍（Why Not）**：
  - 实时通道未采用异步 QoS1，避免弱网下 `esp-mqtt` outbox 积压内存并与 Latest-Wins 语义冲突；
  - 本次未合并实施 P5（MQTT PUBACK 滑动窗口），控制单次改动风险面，留待后续独立演进。
- **兼容性与不变量核对**：`cache_entry_t` 二进制结构、分区表与 GPIO 映射均未改动；OTA 自检已纳入 `s_live_task_alive`；`ai-workflow/STATES.md` 已同步更新 `net_mqtt`、`app_main`、`edge_config` 契约。

## 4. 前后效果与数据对比
| 维度 / 指标 | 改动前 (Before) | 改动后 (After) | 数据来源 / 验证条件 |
|---|---|---|---|
| 遥测 Topic 与顺序 | 单 Topic，每轮 5 条旧数据穿插 1 条新数据（乱序） | `live` 实时最新值 + `history` 严格按 `(boot, seq)` FIFO | `app_main.c` + `test_dual_channel_payload.py` + Wokwi 串口日志 |
| 跨重启唯一标识 | 仅开机相对毫秒 `ts`（重启归零） | NVS `"gw_sys"` 持久化 `boot_id` + 启动内单调 `seq` | `wokwi-cli` 实测：`boot_id=1`, `seq=1..22` |
| 实时通道发送延迟 | 与历史补传串行，受 100ms 延迟与 PUBACK RTT 阻塞 | 独立 `mqtt_live_task` QoS0 直发，实测约 8–12ms（不等待历史 40–90ms RTT） | `wokwi-cli . --timeout 25000` 真连 `broker.emqx.io` 串口时间戳 |
| 离线缓存补传 | 联网后每条间隔 100ms + 长度 1 队列覆盖丢点 | 深度 16 历史队列防丢点，单条间隔 10ms；2 条离线记录在联网后 257ms 内 PUBACK 排空 | `wokwi-cli` 实测：`drained=2, remain=0` |
| 固件体积（`ota_0` 2.5MB） | `0x1634c0` 字节（44% free） | `0x163ab0` 字节（44% free，+1,520B） | `idf.py build` 输出 |
| 宿主机单测 | 12 tests OK | 15 tests OK（零回归） | `python -m unittest discover -s tests -v` |

## 5. 验证证据与防回归
- **守护测试**：新增 `tests/test_dual_channel_payload.py`（3 条）+ 既有 `tests/test_cache_ring_recovery.py`（6 条）+ `tests/test_ai_workflow_sync.py`（6 条），共 15/15 `PASS`。
- **交付验证**：`python -m unittest discover -s tests -v`（`PASS`）、`idf.py reconfigure; idf.py build`（`PASS`，零新增警告）、`wokwi-cli . --timeout 25000`（`PASS`，真连 `broker.emqx.io` 验证 `boot_id=1`、断网入 Flash FIFO、PUBACK 补传与双通道并行发送）。
- **衍生沉淀**：无（`ai-workflow/STATES.md` 已随代码同步）。
