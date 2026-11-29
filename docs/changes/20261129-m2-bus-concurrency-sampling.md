# 加固双核 Modbus 总线并发、RS485 方向控制与确定性采样节拍

- **日期**：2026-11-29
- **类型**：`bugfix`
- **关联任务**：`.ai-tasks/20261129-m2-bus-concurrency-sampling/task.md`（`specs/v1.1/tasks.md` Task 2.1 ~ 2.3）
- **涉及模块/文件**：`components/modbus_rtu/modbus_rtu.c`、`main/Kconfig.projbuild`、`sdkconfig.defaults`、`main/app_main.c`、`components/net_mqtt/net_mqtt.c`、`tests/host_c/esp_idf_shim.{h,c}`、`tests/test_modbus_protocol.py`、`ai-workflow/STATES.md`
- **标签**：`#modbus` `#rs485` `#dual-core` `#twdt` `#mqtt`

## 1. 问题 / 需求背景
- **现象或目标**：v1.0 在 `SIMULATE_SENSOR=y` 下掩盖了真实 RS485 总线并发与外设路径的若干隐患：双核并发访问同一 UART 存在帧交错风险；缺少 RS485 半双工方向控制与 5 字节异常帧快速识别；`sensor_poll_task` 采样周期叠加轮询耗时产生正向漂移；`WIFI_EVENT_STA_DISCONNECTED` 未唤醒等待中的 QoS1 PUBACK；在线直发失败回退 `edge_cache_push()` 忽略返回值。
- **为何判定为问题 / 必要性**：违背 `AGENTS.md` 不变量 #1（双核协同与 TWDT 安全）、#4（At-Least-Once PUBACK 与断网恢复）与 #6（硬件/仿真配置对齐）。

## 2. 排查过程与根因
- **排查链路**：结合 `specs/v1.1/design.md` §2.2 与源码逐行核对 `modbus_rtu.c`、`app_main.c` 及 `net_mqtt.c` 状态机。
- **根本原因**：
  1. `modbus_read_registers()`（Core 1 `sensor_poll_task`）与 `modbus_write_single_register()`（Core 0 `set_relay` / `factory_reset`）共用 `s_uart_num` 无互斥保护。
  2. `uart_set_pin()` 未绑定 DE/RE 引脚且未调用 `uart_set_mode(..., UART_MODE_RS485_HALF_DUPLEX)`；读路径固定等待 `expected_len` 字节，遇 5 字节异常帧时白等 `300ms` 超时。
  3. `sensor_poll_task` 在 `modbus_poll_all()` 之后才累加 `elapsed < s_poll_interval_ms` 睡眠；`wifi_event_handler` 在 `WIFI_EVENT_STA_DISCONNECTED` 分支未调用 `abort_pending_puback()`；`app_main.c` 在线直发失败分支未检查 `edge_cache_push()` 返回值。

## 3. 解决方案与设计依据
- **核心改动思路**：
  1. 在 `modbus_rtu.c` 引入 `s_bus_mutex`（`MODBUS_BUS_LOCK_TIMEOUT_MS=1000U`）保护完整半双工事务；新增 `CONFIG_GATEWAY_RS485_DE_PIN`（默认 `-1`），`>=0` 时绑定 RTS 并启用 `UART_MODE_RS485_HALF_DUPLEX`；`modbus_read_registers()` 改为先读 3 字节帧头，命中 `func | 0x80` 时补读 2 字节 CRC 即返回 `ESP_ERR_INVALID_RESPONSE`。
  2. `app_main.c::sensor_poll_task` 改用 `cycle_start` 绝对唤醒时刻推进节拍，保持 `<= 500ms` 分片喂狗并即时响应 `s_poll_interval_ms` 调小，轮询超时跨周期时自动重同步防突发补跑；检查 `edge_cache_push()` 返回值，失败时记 `GW_LOG_ERROR` 并累加 `s_cache_drop_cnt`。
  3. `net_mqtt.c::wifi_event_handler` 在 `WIFI_EVENT_STA_DISCONNECTED` 立即调用 `abort_pending_puback(ESP_ERR_INVALID_STATE)`。
- **备选方案与取舍（Why Not）**：未采用“单主站任务 + 异步请求队列”重构 `set_relay`，避免牵动 `app_main` 下行指令同步回执状态机，保持公共 API 签名零破坏。
- **兼容性与不变量核对**：`CONFIG_GATEWAY_RS485_DE_PIN` 默认 `-1` 与 `diagram.json` 完全兼容；已同步 `ai-workflow/STATES.md` 及 `tests/host_c/esp_idf_shim.{h,c}`。

## 4. 前后效果与数据对比
| 维度 / 指标 | 改动前 (Before) | 改动后 (After) | 数据来源 / 验证条件 |
|---|---|---|---|
| 固件体积 (`esp32_s3_edge_gateway.bin`) | `0x163ab0` bytes (44% free) | `0x163c30` bytes (44% free) | `idf.py build` 实测（零新增警告） |
| 宿主机 Python 单测 | 15 ok / 1 FAIL（缺本机 gcc） | 20 ok / 1 FAIL（含 5 个新增 Modbus 用例） | `python -m unittest discover -s tests -v` |
| Wokwi 仿真采样周期（`1000ms` 档） | 轮询耗时叠加到周期后 | `seq=1..22` 严格锁定 `1000ms` 推进（`12651 -> 13651 -> ... -> 23651`），零 TWDT 复位 | `wokwi-cli --timeout 25000 .` 串口日志 |

## 5. 验证证据与防回归
- **守护测试**：`tests/test_modbus_protocol.py`（新增）、`tests/test_ai_workflow_sync.py`、`tests/test_dual_channel_payload.py`、`tests/test_cache_ring_recovery.py`。
- **交付验证**：`idf.py reconfigure && idf.py build`（`PASS`）、`python -m unittest discover -s tests -v`（20 `PASS` + 1 `PRE_EXISTING` 缺本机 C 编译器）、`wokwi-cli --timeout 25000 .`（`PASS`；外部 MQTTX 并发 `set_relay` 与物理 `[N]` 键交互为 `MANUAL`）。
- **衍生沉淀**：无（未新增通用陷阱文件）。
