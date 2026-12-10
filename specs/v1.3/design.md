# Design & Architecture Notes: esp32-s3-edge-gateway v1.3

> 本文件记录 `v1.3` 里程碑（并发隔离、锁争用消除与控制面低延迟优化）的问题背景、代码级根因诊断、改造前实测基线、备选方案取舍（Why Not）与跨模块排雷推演。
> 最终确定的目标态执行清单见 [tasks.md](tasks.md)；规划规范见 [.agents/skills/plan-tasks/SKILL.md](../../.agents/skills/plan-tasks/SKILL.md)。
> 代码现状与行号基于 `v1.2` 冻结基线，实施前须按 `CORE.md` Step 2 重新核对。

## 1. 背景与改造前实测基线

`v1.2` 完成了 `edge_storage`、`gateway_ui` 与 `main/` 的物理模块化拆分与组件单向解耦。随后的全仓并发锁审计与 Wokwi 改造前压测基线（[bench-wokwi-baseline-before.md](../../tools/reports/bench-wokwi-baseline-before.md)）暴露出四类运行时并发与队头阻塞（HOL Blocking）瓶颈：

| 场景 / 指标 | 改造前 Wokwi 基线（Before） | 根因定位 |
|---|---|---|
| 稳态采样 (`steady`, 20s @ 1000ms) | `live=19` / `history=19`，缺口 `0`，`MaxJitter=0.0ms`，`get_status` RTT `671.0ms` | 稳态正常；实时流已走独立 QoS0 通道（不抢 `s_pub_mutex`） |
| 控制面冲击 (`cmd_burst`, 24 条 @ 6 msg/s) | 送达 `24/24`（`100%`），但 RTT **`P50=945.0ms / P95=2504.2ms / P99=3038.4ms / Max=3172.0ms`** | `cmd_handler_process_pending()` 串行挤在 `mqtt_upload_task` 内，且 `cmd_ack` 与历史通道共用 `net_mqtt_publish_qos1_sync()` 的 `s_pub_mutex` 停等锁 |
| 存储跨核与跨分区争用 | 代码审计确认高危路径（高频采样 + 日志擦写 / UI 翻页时触发） | `cache` 与 `syslog` 共用 `s_flash_mutex`；Core 1 采集任务读统计计数值需抢 `s_flash_mutex`；`ui_screen_syslog` 持 `lvgl_port_lock()` 嵌套 `s_flash_mutex` 循环读 Flash |
| 总线与协议边界竞态 | 代码审计确认中高危边界 | `net_mqtt` 单槽位 `s_last_puback_msg_id` 在并发 QoS1 下存在高频覆写风险；`edge_syslog_flush()` 存在 `s_log_writer_busy` 判空空窗；离线 RS485 从站无退避会霸占 `s_bus_mutex` |

> **基线对比口径说明**：现有 [bench-wokwi-baseline-before.md](../../tools/reports/bench-wokwi-baseline-before.md) 已包含 `steady (1000ms)` 与 `cmd_burst` 实测数据，这两项作为严格的 `Before vs After` 同口径对比；`--interval-ms 200` 与 `--mode backfill` 在改造后 Checkpoint 按绝对不变量验收（`drops == 0`、`missing_gaps == 0`、`cmd_probe` 无超时不断联、实时通道零饿死），也可在动手前按需补采改造前基线。

## 2. 现状诊断与改造方案（按里程碑）

### 2.1 M1 Flash 锁域拆分、统计量原子化与 UI 锁嵌套解除

| 问题 | 现状位置 | 影响 |
|---|---|---|
| 跨分区全局单锁 | `components/edge_storage/edge_storage.c` 与 `edge_syslog.c` 共用 `s_flash_mutex`；`syslog_writer_task`（Core 0, prio 2）持锁批量写 8 条日志并可能触发 4KB 扇区擦除 | 低优先级日志擦写直接阻塞高优先级历史缓存操作与 Core 1 查询 |
| 纯统计与状态 getter 抢 Flash 锁 | `main/telemetry_service.c` 的 `push_ui_snapshot()`（Core 1, prio 5）每次采样调用 `edge_cache_pending_count()` / `edge_cache_total_drained()`；`edge_cache_is_v3_active()` 同样持 `s_flash_mutex` | Core 1 最高优先级采集任务会被 Core 0 低优先级日志擦写或 UI 翻页卡住数十至数百 ms |
| LVGL 锁嵌套 Flash I/O 锁 | `components/gateway_ui/gateway_ui.c` 先持 `lvgl_port_lock(100)`，再调 `ui_screen_syslog_refresh_locked()` → `edge_syslog_read_reverse()` 持 `s_flash_mutex` 循环读 Flash | 用户下翻历史日志越深（`skip_newest` 越大），LVGL 渲染线程与 Flash 锁一起被锁死越久 |
| `edge_syslog_flush()` 判空空窗 | `components/edge_storage/edge_syslog.c`：`syslog_writer_task` 在 `xQueueReceive()` 返回后才置 `s_log_writer_busy = true` | 队列刚被取空而 `busy` 尚未置位的窗口内，跨核 `edge_syslog_flush()` 会误判刷盘完成提前重启丢尾日志 |
| 契约文档重复项 | `ai-workflow/STATES.md` 存在两份重复的 `gateway_ui` 登记块（L47–53 与 L95–101） | 后续维护易漏改其一导致状态契约漂移 |

**目标边界**：
- 在 `edge_storage` 内部将 `s_flash_mutex` 拆分为独立的 `s_cache_mutex` 与 `s_syslog_mutex`（两者严禁嵌套获取）。
- 将 `s_cache_pending_cnt`、`s_cache_total_pushed`、`s_cache_total_drained`、`s_cache_corrupt_cnt`、`s_cache_v3_active`、`s_log_valid_cnt`、`s_log_drop_cnt` 改用 C11 `_Atomic`（`<stdatomic.h>`）同步读写，读路径完全无锁。
- 为 `edge_syslog` 引入原子在途计数 `s_log_inflight`：**入队前先 `atomic_fetch_add(1)`，若 `xQueueSend != pdTRUE` 立即 `atomic_fetch_sub(1)` 回滚，后台任务落盘写完一条后 `atomic_fetch_sub(1)`**（严禁“入队成功后再递增”，防止双核下消费者先递减引发无符号下溢成 `0xFFFFFFFF` 死等）；同时在 `edge_syslog_prepare_queue()` 清零，在 `!s_log_task` 宿主机同步直排分支同步递减。
- `ui_screen_syslog` 改为两阶段刷新：先在 `lvgl_port_lock()` 外读出本页 `SYSLOG_PAGE_ROWS` 条记录快照与 `total`，再持 LVGL 锁做脏检查与控件渲染；同步在 `STATES.md` 合并去重 `gateway_ui` 登记块。

### 2.2 M2 `net_mqtt` 并发加固、控制面独立任务化与历史队列防溢丢

| 问题 | 现状位置 | 影响 |
|---|---|---|
| 单槽位 `s_last_puback_msg_id` 在并发 QoS1 下高频覆写 | `components/net_mqtt/net_mqtt.c`（L90–107、L414–437）：任何非 `s_pending_msg_id` 的 `PUBACK` 均覆写单变量 `s_last_puback_msg_id` | 若先开启异步 `cmd_ack`（两路 QoS1 并发在途），`cmd_burst` 产生的 `cmd_ack` PUBACK 会持续覆写 `s_last_puback_msg_id`，把历史通道的极小竞态放大为高频 3s 假超时与重复落盘 |
| 控制面耦合于 `mqtt_upload_task` 且抢同一 `s_pub_mutex` | `main/telemetry_service.c` 与 `main/cmd_handler.c` | 实测 `cmd_burst` RTT 尾延迟高达 `P95=2504.2ms / Max=3172.0ms`；历史补传或超时会队头阻塞下行控制指令与 `ota_result` 上报 |
| 高频采样队列偏小 + 内层同步直发/补传饥饿 | `main/telemetry_service.c`（L208–269、L326–347、L379）：`s_history_queue` 硬编码深度 `16`；在线无积压时内层 `while (xQueueReceive)` 每条都做同步 `publish_qos1_sync`，v2 补传 `while (drained < 5)` 最多连堵 5 次 | 200ms 高频采样下仅扛 `3.2s` 易溢丢；且采样快于 Broker RTT 时内层 `while` 无法排空，持续饿死外层 `ota_self_test_tick()` 与 `push_ui_snapshot()`；此外 `s_mqtt_pub_cnt` 跨核读写未原子化 |

**目标边界（严格按依赖顺序分 3 步实施，每步 ≤4 个手写文件）**：
1. **前置加固 `net_mqtt`（Task 2.1）**：
   - 将单槽位 `s_last_puback_msg_id` 替换为 **16 槽环形最近确认表**（纯 C11 头文件 `components/net_mqtt/net_mqtt_puback_ring.h`，接入 `tests/host_c/test_host_runner.c` 直接编译单测），在 `s_puback_lock` 临界区内按 `msg_id` 精确匹配并消费；在 `s_pub_mutex` 内发起新一轮同步发布前清空环形表，杜绝异步 `cmd_ack` PUBACK 冲刷或前一条超时迟到 PUBACK 覆写。
   - 将 `net_mqtt_publish()` 改为异步非阻塞 QoS1 入队（`esp_mqtt_client_enqueue(..., qos=1, store=true)`），彻底绕开 `s_pub_mutex`。
2. **拆出独立控制面任务 `cmd_task`（Task 2.2）**：
   - 在 `cmd_handler` 中创建固定于 Core 0、优先级高于 `mqtt_upload` 的常驻任务 `cmd_task`（`<= 500ms` 阻塞收队喂 TWDT），移除 `mqtt_upload_task` 中的 `cmd_handler_process_pending()`；适当扩大 `s_cmd_queue` 深度并在 `get_status` 的 `stack_hwm` 新增向后兼容字段 `cmd_task`。
   - 常规下行回执与 `ota_result` 走异步 `net_mqtt_publish()`；**`reboot` 与 `rollback` 终结性指令显式保留同步 `net_mqtt_publish_qos1_sync()` 发回执**（`cmd_handler_publish_ack_sync()`），确保重启前 Broker 已收到回执。
3. **历史队列防溢丢、消除循环饥饿与 OTA 自检闭环（Task 2.3）**：
   - 使用源码宏将 `s_history_queue` 深度从 `16` 扩大至 `64`（仅增约 ~1.5KB SRAM，不新增冗余 Kconfig），并将跨核读写的 `s_mqtt_pub_cnt` 改为 `_Atomic uint32_t`。
   - 限制 `mqtt_upload_task` 单轮外循环**最多执行 1 次在线同步直发**（离线或有积压时仍可连续吸干队列入 Flash），且 v2 补传每次完成单条 PUBACK 后立即让回主循环，消除内层循环对 `ota_self_test_tick()` 与 `push_ui_snapshot()` 的饥饿。
   - 在 `ota_self_test` 中补齐 `is_cmd_alive` 存活检查，闭合新 `cmd_task` 的自检防变砖链路。

### 2.3 M3 Modbus 离线从站退避与全量回归收口

| 问题 | 现状位置 | 影响 |
|---|---|---|
| 离线 Modbus 从站无退避 | `components/modbus_rtu/modbus_rtu.c`（L165–228、L347–366）：`modbus_read_registers()` 持 `s_bus_mutex` 跨越 UART 超时（单次最坏 700ms），且 `modbus_poll_all()` 对离线从站每周期仍继续轮询并无条件执行 `vTaskDelay(50)` | 实机 RS485 模式下若某从站掉线且采样周期较短（200~500ms），`sensor_poll_task` 会长期霸占 `s_bus_mutex`，导致 `set_relay` 频繁等待 `1000ms` 超时失败，并浪费 50ms 帧间延时 |

**目标边界**：
- 在 `modbus_rtu.c` 内部使用**静态平行数组**维护各从站退避状态（不改动公共头文件 `modbus_rtu.h` 中的 `modbus_dev_t` 结构体 ABI），并在 `modbus_rtu_init()` 中重置从站运行态与退避状态。
- 连续失败达到 `err_cnt >= 5` 判定离线后，按退避周期跳过轮询且**同时跳过该从站末尾的 `vTaskDelay(pdMS_TO_TICKS(50))`**；到期探测成功则立即清零退避恢复正常轮询。
- 在宿主机测试桩 `tests/host_c/esp_idf_shim.{h,c}` 中增加 `shim_uart_tx_count()` / `shim_uart_reset()`，由 `tests/host_c/test_host_runner.c` 直接编译真实 `modbus_rtu.c` 验证退避跳过发送与恢复探测。

## 3. 备选方案取舍（Why Not）

1. **为什么历史通道保留 Stop-and-Wait + 批量打包（Batching），暂不改为滑动窗口（Pipelining W = N）？**
   - 底层 `cache` 分区是 **NOR Flash 顺序 FIFO 环形队列**，逻辑删除（`1 -> 0`）必须从队头 `s_cache_read_off` 顺序推进，不能制造中间空洞；滑动窗口即使收到乱序 PUBACK 也必须等队头 ACK 才能推进 Flash 读指针，且需维护预读游标与断线回退状态机。
   - 现有 **v3 紧凑格式 + 批量打包（`CONFIG_GATEWAY_HISTORY_BATCH_SIZE = 8~16`）** 在单 TCP 连接上 1 个 RTT 即可发 16 条并一次性确认，兼具高吞吐、低包头开销与简单掉电一致性；加上 M2 拆出独立 `cmd_task` + 异步 `cmd_ack` 后，历史停等已不再阻塞实时遥测（QoS0）与下行控制面。
2. **为什么不把 `s_history_queue` 深度做成 Kconfig 项？**
   - `s_history_queue` 深度属于内部缓冲工程参数而非用户部署契约，用源码宏 `HISTORY_QUEUE_DEPTH` 定义即可避免无谓膨胀 `Kconfig.projbuild` 与 `sdkconfig.defaults`（同时避免破坏外部配置基线）。
3. **为什么 `reboot` / `rollback` 不改用异步 `cmd_ack`？**
   - 这两条指令紧接着就会调用 `esp_restart()` 或回滚重启；异步 `esp_mqtt_client_enqueue` 若恰逢底层 TCP 拥塞或正在重传其他包，仅靠固定延时无法保证回执已送达 Broker。仅对这两条终结性指令保留同步 `net_mqtt_publish_qos1_sync()`，既不拖慢高频常规控制指令，又能保住重启前最后一条回执的可靠性。
4. **为什么 `net_mqtt` 环形表测试不写在 `tests/test_dual_channel_payload.py`？**
   - `test_dual_channel_payload.py` 是纯 Python 遥测 JSON 路由模型，不编译也不调用 `net_mqtt.c`。把环形匹配抽为纯 C 头文件直接编入 `tests/host_c/test_host_runner.c`，才能避免“Python 假单测与 C 真实实现脱节”。

## 4. 跨模块排雷与不变量核对

1. **C11 `<stdatomic.h>` 跨编译器兼容性（Xtensa GCC + 宿主机 MinGW GCC）**：
   - ESP-IDF v5.4 与宿主机 `-std=c11` 均原生支持 `<stdatomic.h>`；实施 1.1 时须保证宿主机 C 单测与 `idf.py build` 均 `-Wall -Wextra -Werror` 零警告。
2. **`edge_syslog` 原子在途计数防下溢与多入口一致性**：
   - 唯一合法顺序：`atomic_fetch_add(&s_log_inflight, 1)` → `xQueueSend()` → 失败则 `atomic_fetch_sub(&s_log_inflight, 1)`；消费者仅在成功 `xQueueReceive()` 且完成 `syslog_write_one_locked()` 后执行 `atomic_fetch_sub(&s_log_inflight, 1)`；`edge_syslog_prepare_queue()` 清空旧队列时同步 `atomic_store(&s_log_inflight, 0)`；`edge_syslog_flush()` 的 `!s_log_task` 宿主机直排分支同样按条递减。
3. **新增 `cmd_task` 的栈预算、TWDT 与 OTA 自检闭环**：
   - `cmd_task` 需调用 `cJSON`、mbedTLS HMAC-SHA256、Modbus 写寄存器与 NVS，栈配额预留 `4096B`~`5120B`，在 `M2.4 Checkpoint` 通过 `get_status` 的 `stack_hwm.cmd_task` 实测校准；必须接入 TWDT（`<= 500ms` 阻塞收队喂狗，守住不变量 #1），并在 Task 2.3 接入 `ota_self_test`。
4. **双锁拆分的锁顺序规范**：
   - `s_cache_mutex` 与 `s_syslog_mutex` 严禁互相嵌套获取；`ui_screen_syslog` 严格在 `lvgl_port_lock()` 之外读取 `edge_syslog`，消除 LVGL 锁与 Flash 锁的嵌套。
5. **不破坏既有 Python 单测契约**：
   - `tests/test_dual_channel_payload.py` 现有断言（`maxlen=16`、`batch_limit=5`）保持不动，避免无谓触发红线 `#5`；真实 C 并发与退避逻辑全部由 `tests/host_c/test_host_runner.c` 守护。
