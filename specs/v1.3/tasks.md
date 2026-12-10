# Implementation Plan: esp32-s3-edge-gateway v1.3 (Concurrency Isolation, Lock Contention Elimination & Control-Plane Low Latency)

> **Status**: `Completed (Frozen)`
> **Design & Architecture Notes**: [design.md](design.md)
> **Predecessor**: [../v1.2/tasks.md](../v1.2/tasks.md)

## Goals & Traceability Index

- **G1 (`edge_storage` Lock Granularity & Lock-Free Metrics)**: 拆分 `cache` 与 `syslog` 共享的粗粒度 `s_flash_mutex`，将只读统计与模式状态原子化，消除 Core 1 采集任务被低优先级日志落盘阻塞的跨核锁争用，并根治 `edge_syslog_flush()` 的判空竞态窗口（关联 `AGENTS.md` 不变量 #1, #2, #3）。
- **G2 (`gateway_ui` Lock-Nesting Elimination)**: 解除 `ui_screen_syslog` 刷新路径的「`lvgl_port_lock` 嵌套 Flash 锁」问题，先在 LVGL 锁外读取 Flash 日志快照再持锁刷新控件，同时清理 `STATES.md` 重复登记块（关联不变量 #1, #6）。
- **G3 (Concurrent QoS1 Hardening & Control-Plane Decoupling)**: 先加固 `net_mqtt` 并发 PUBACK 多槽防覆写并提供异步 QoS1 入队，再拆出独立高优先级 `cmd_task`、扩大历史队列缓冲并消除内层同步发送/补传循环饥饿，显著降低控制面尾延迟并守住高频采样防溢丢与 OTA 自检闭环（关联不变量 #1, #4, #5）。
- **G4 (Modbus Offline Slave Backoff)**: 为 `modbus_rtu` 离线从站引入退避降频机制（不改公共结构体 ABI），避免死设备在高频轮询下长期霸占 RS485 `s_bus_mutex` 饿死 `set_relay` 控制指令（关联不变量 #1, #6）。

---

## Tasks

- [x] 1. Flash 锁域拆分、统计量原子化与 UI 锁嵌套解除 (`M1`: `G1`, `G2`)
  - [x] 1.1 拆分 `edge_storage` 缓存/日志互斥锁、原子化只读统计并修复 `edge_syslog_flush` 竞态 ([design.md §2.1, §4](design.md))
    - Meta: `Track: R | Redlines: #6 | Verify: full | Depends on: none`
    - Files: `components/edge_storage/priv_include/storage_internal.h`, `components/edge_storage/edge_storage.c`, `components/edge_storage/edge_syslog.c`, `tests/host_c/test_host_runner.c` (sync: `ai-workflow/STATES.md`)
    - Spec:
      - 将 `cache` 与 `syslog` 共用的 `s_flash_mutex` 拆分为独立的 `s_cache_mutex` 与 `s_syslog_mutex`（两者严禁嵌套获取），消除低优先级 `syslog_wr` 扇区擦写对缓存读写与 Core 1 查询的跨分区阻塞（守住不变量 #1, #2）。
      - 将 `s_cache_pending_cnt`、`s_cache_total_pushed`、`s_cache_total_drained`、`s_cache_corrupt_cnt`、`s_cache_v3_active`、`s_log_valid_cnt`、`s_log_drop_cnt` 改为 C11 `_Atomic` 同步读写，使只读统计与模式查询完全无锁，避免 Core 1 `sensor_poll_task` 在 `push_ui_snapshot()` 中等待 Flash 互斥锁。
      - 修复 `edge_syslog_flush()` 与 `syslog_writer_task` 的判空竞态：引入原子在途计数 `s_log_inflight`，**入队前先 `atomic_fetch_add(1)`，若 `xQueueSend != pdTRUE` 立即 `atomic_fetch_sub(1)` 回滚，落盘写完后 `atomic_fetch_sub(1)`**；同步在 `edge_syslog_prepare_queue()` 清零，并在 `!s_log_task` 宿主机直排分支按条递减，杜绝双核下溢死等与重启前尾日志丢失。
      - 在 `tests/host_c/test_host_runner.c` 中直接引入 `storage_internal.h` 补齐双锁独立性、无锁统计一致性与 `edge_syslog_flush()` 边界测试（不修改既有 shim 夹具），确保 `-std=c11 -Wall -Wextra -Werror` 零警告。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `idf.py build` 零新增警告

  - [x] 1.2 解除 `gateway_ui` Syslog 页「LVGL 锁嵌套 Flash 锁」并清理 `STATES.md` 重复块 ([design.md §2.1](design.md))
    - Meta: `Track: R | Redlines: #6 | Verify: full | Depends on: 1.1`
    - Files: `components/gateway_ui/priv_include/ui_internal.h`, `components/gateway_ui/ui_screen_syslog.c`, `components/gateway_ui/gateway_ui.c` (sync: `ai-workflow/STATES.md`)
    - Spec:
      - 将 `ui_screen_syslog` 刷新拆为两阶段：先在 `lvgl_port_lock()` 之外读取 `edge_syslog_count()` 与 `edge_syslog_read_reverse()` 至局部快照结构，再获取 `lvgl_port_lock()` 执行脏检查与 LVGL 控件更新，彻底解除 LVGL 渲染锁与 Flash I/O 锁的嵌套。
      - 保持既有分页偏移钳位、6 行卡片脏刷新缓存、四键消抖响应与 10s 空闲息屏唤醒语义不变（守住不变量 #1, #6）。
      - 同步合并 `ai-workflow/STATES.md` 中两份重复的 `gateway_ui` 登记块，保留唯一权威条目。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `idf.py build` 零新增警告
    - Hardware/Sim Gate: 在 1.3 Checkpoint 验证 Wokwi 仿真下高频写入日志期间 `[P]`/`[U]`/`[D]` 翻页无卡顿或死锁

  - [x] 1.3 Checkpoint — M1 存储锁域与 UI 解耦回归收口
    - Meta: `Track: N | Redlines: none | Verify: full | Depends on: 1.1, 1.2`
    - Files: none
    - Spec:
      - 执行全量宿主机 C/Python 单测与 `idf.py build`，并在 Wokwi 下核对主屏与 Syslog 页交互、无锁统计更新与 200ms 采样周期抖动。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `idf.py build` 零新增警告
    - Hardware/Sim Gate: Wokwi 仿真验证四键切换、Syslog 倒序翻页以及 `tools/wokwi_stress_bench.py --mode steady --interval-ms 200` 下的采样抖动

- [x] 2. `net_mqtt` 并发加固、控制面独立任务化与历史队列防溢丢 (`M2`: `G3`)
  - [x] 2.1 加固 `net_mqtt` 并发 PUBACK 多槽防覆写并将 `net_mqtt_publish()` 改为异步 QoS1 入队 ([design.md §2.2, §3](design.md))
    - Meta: `Track: R | Redlines: #5, #6 | Verify: full | Depends on: 1.3`
    - Files: `components/net_mqtt/net_mqtt_puback_ring.h`, `components/net_mqtt/net_mqtt.c`, `tests/host_c/test_host_runner.c`, `tests/test_c_host_suite.py` (sync: `ai-workflow/STATES.md`)
    - Spec:
      - 新增纯 C11 无依赖内部头文件 `components/net_mqtt/net_mqtt_puback_ring.h`（≥16 槽环形最近已确认 `msg_id` 匹配表），替换 `net_mqtt.c` 中的单槽位 `s_last_puback_msg_id`；在 `s_pub_mutex` 内发起新一轮同步发布前重置环形表，在 `s_puback_lock` 临界区内精确匹配并消费 `msg_id`，彻底消除并发异步 QoS1 或超时迟到 PUBACK 引发的覆写假超时竞态（守住不变量 #4）。
      - 将 `net_mqtt_publish()` 改为异步非阻塞 QoS1 入队（`esp_mqtt_client_enqueue(..., qos=1, store=true)`），绕开 `s_pub_mutex`；保持 `net_mqtt_publish_qos1_sync()` 与 `net_mqtt_publish_qos0()` 外部签名和断连提前唤醒语义零变化。
      - 在 `tests/test_c_host_suite.py` 添加 `components/net_mqtt` 头路径，在 `tests/host_c/test_host_runner.c` 中直接编译测试多路并发 PUBACK 交错到达、迟到旧 `msg_id` 不覆写新 `msg_id`、重复消费防护与满环回绕边界。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `idf.py build` 零新增警告

  - [x] 2.2 拆出独立高优先级 `cmd_task` 并将常规 `cmd_ack` 切至异步 QoS1 ([design.md §2.2, §3, §4](design.md))
    - Meta: `Track: R | Redlines: #6 | Verify: full | Depends on: 2.1`
    - Files: `main/cmd_handler.h`, `main/cmd_handler.c`, `main/telemetry_service.c`, `main/app_main.c` (sync: `ai-workflow/STATES.md`)
    - Spec:
      - 在 `cmd_handler` 中新增 `cmd_handler_start()` 创建固定于 Core 0、优先级高于 `mqtt_upload` 的独立常驻任务 `cmd_task`（`xQueueReceive(..., <= 500ms)` 分片喂 TWDT 20s），提供 `cmd_handler_is_alive()` 与 `cmd_handler_get_stack_hwm_bytes()`，并在 `get_status` 的 `stack_hwm` 中向后兼容新增 `cmd_task` 栈高水位字节数（守住不变量 #1, #4）。
      - 从 `mqtt_upload_task` 移除串行的 `cmd_handler_process_pending()` 调用，由 `app_main.c` 统一拉起 `cmd_task`；适当扩大 `s_cmd_queue` 深度并保持队满非阻塞丢弃与告警语义不变。
      - 常规下行指令回执与 `ota_result` 通过 `cmd_handler_publish_ack()` 改调异步 `net_mqtt_publish()` 彻底脱离 `s_pub_mutex`；**`reboot` 与 `rollback` 终结性指令显式保留同步 `net_mqtt_publish_qos1_sync()` 发回执**，确保重启前 Broker 已收到回执。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `idf.py build` 零新增警告
    - Hardware/Sim Gate: 在 2.4 Checkpoint 对比改造前后 `cmd_burst` RTT（基线 `P95=2504.2ms / Max=3172.0ms`）与 `backfill` 期间并发 `cmd_probe` RTT

  - [x] 2.3 扩大历史队列防溢丢、消除内层同步发送饥饿并闭合 `cmd_task` OTA 自检 ([design.md §2.2, §3, §4](design.md))
    - Meta: `Track: R | Redlines: #6 | Verify: full | Depends on: 2.2`
    - Files: `main/telemetry_service.c`, `main/ota_self_test.h`, `main/ota_self_test.c`, `main/app_main.c` (sync: `ai-workflow/STATES.md`)
    - Spec:
      - 使用源码宏 `HISTORY_QUEUE_DEPTH` 将 `s_history_queue` 深度从 `16` 扩大至 `64`（覆盖 200ms 高频采样 + PUBACK 超时窗口，不改 Kconfig/sdkconfig），并将跨核读写的 `s_mqtt_pub_cnt` 改为 `_Atomic uint32_t`。
      - 消除 `mqtt_upload_task` 两处循环饥饿：在线无积压路径每轮外循环**最多执行 1 次同步 `net_mqtt_publish_qos1_sync()`**（离线或存在 Flash 积压时仍可连续吸干队列入 Flash）；v2 兼容补传每完成 1 条 PUBACK 后即让回外循环优先消费队列、刷新 UI 与推进 `ota_self_test_tick()`（守住不变量 #1, #4）。
      - 在 `ota_self_test_ctx_t` 中接入 `is_cmd_alive` 回调并纳入 `ota_self_test_tick()` 确认条件，闭合四核心任务存活 + Wi-Fi/MQTT/Broker ACK 的防变砖自检链路（守住不变量 #5）。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `idf.py build` 零新增警告

  - [x] 2.4 Checkpoint — M2 控制面低延迟与补传并发压测收口
    - Meta: `Track: N | Redlines: none | Verify: full | Depends on: 2.1, 2.2, 2.3`
    - Files: none
    - Spec:
      - 全量通过宿主机单测与 `idf.py build`，使用 `tools/wokwi_stress_bench.py` 采集改造后压测报告：
        - 同口径 Before/After 对比（对照 [bench-wokwi-baseline-before.md](../../tools/reports/bench-wokwi-baseline-before.md)）：`steady (1000ms)` 与 `cmd_burst (24 条 @ 6 msg/s)`，核对控制面 P95/Max RTT 显著下降与 `cmd_task` 栈高水位安全余量；
        - 绝对不变量验收：`--interval-ms 200` 与 `--mode backfill` 下确认 `drops == 0`、`missing_gaps == 0`、补传期间 `live` 通道零饿死且并发 `cmd_probe` 无超时不断联。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `idf.py build` 零新增警告
    - Hardware/Sim Gate: Wokwi 仿真执行 `tools/wokwi_stress_bench.py --mode quick`、`--mode steady --interval-ms 200` 及 `--mode backfill`，输出对比报告

- [x] 3. Modbus 离线从站退避与 v1.3 全量回归收口 (`M3`: `G4`)
  - [x] 3.1 为 `modbus_rtu` 离线从站引入退避降频机制防止霸占 RS485 总线 ([design.md §2.3](design.md))
    - Meta: `Track: R | Redlines: #5, #6 | Verify: full | Depends on: 2.4`
    - Files: `components/modbus_rtu/modbus_rtu.c`, `tests/host_c/esp_idf_shim.h`, `tests/host_c/esp_idf_shim.c`, `tests/host_c/test_host_runner.c` (sync: `ai-workflow/STATES.md`)
    - Spec:
      - 在 `modbus_rtu.c` 内部以静态平行数组维护各从站退避计数（不改动公共头文件 `modbus_rtu.h` 的 `modbus_dev_t` 结构体 ABI），并在 `modbus_rtu_init()` 中重置从站在线态、错误计数与退避状态。
      - 在 `modbus_poll_all()` 硬件 RS485 轮询路径中，对连续失败达到离线阈值（`err_cnt >= 5`）的从站按退避步长跳过轮询，且**跳过时一并跳过该从站末尾的 `vTaskDelay(pdMS_TO_TICKS(50))`**；到期探测一旦成功立即清零退避恢复正常轮询（守住不变量 #1, #6）。
      - 保持 `SIMULATE_SENSOR` 模拟路径、在线从站轮询节拍、`quality_mask` 位语义与 CRC16/异常帧解析不变。
      - 在 `tests/host_c/esp_idf_shim.{h,c}` 中新增 `shim_uart_tx_count()` / `shim_uart_reset()`，在 `tests/host_c/test_host_runner.c` 补齐真实 C 编译的离线退避跳过发送与恢复探测单测。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `idf.py build` 零新增警告

  - [x] 3.2 Checkpoint — v1.3 全量回归、Before/After 压测对比汇总与里程碑收口
    - Meta: `Track: N | Redlines: none | Verify: full | Depends on: 3.1`
    - Files: none
    - Spec:
      - 执行宿主机全量 C/Python 单测、默认与生产双配置（`sdkconfig.defaults` / `sdkconfig.defaults.prod`）`idf.py build`、各任务栈高水位与堆内存审计，汇总最终压测对比报告，冻结 `v1.3` 里程碑。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + 默认配置与 `sdkconfig.defaults.prod` `idf.py build` 均零新增警告
    - Hardware/Sim Gate: Wokwi 仿真完成 `tools/wokwi_stress_bench.py --mode all`（`steady`/`cmd_burst` 与 [bench-wokwi-baseline-before.md](../../tools/reports/bench-wokwi-baseline-before.md) 做 Before/After 对比；`backfill` 与 `--interval-ms 200` 做绝对不变量核验），确认零 TWDT 复位、零丢包且控制面尾延迟显著改善
