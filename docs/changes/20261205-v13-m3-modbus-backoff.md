# 为 modbus_rtu 离线从站引入指数退避降频机制

- **日期**：2026-12-05
- **类型**：`perf`
- **关联任务**：`.ai-tasks/20261204-v13-m3-modbus-backoff/task.md`
- **涉及模块/文件**：`components/modbus_rtu/modbus_rtu.c`、`tests/host_c/esp_idf_shim.h`、`tests/host_c/esp_idf_shim.c`、`tests/host_c/test_host_runner.c`、`ai-workflow/STATES.md`
- **标签**：`#modbus` `#rs485` `#backoff` `#v1.3`

## 1. 问题 / 需求背景
- **现象或目标**：硬件 RS485 模式下，若某个 Modbus 从站掉线，`modbus_poll_all()` 在每个采样周期仍对该从站发起读寄存器事务，并无条件执行末尾 `vTaskDelay(pdMS_TO_TICKS(50))`。
- **为何判定为问题 / 必要性**：`modbus_read_registers()` 持 `s_bus_mutex` 跨越 UART 读取超时（单次最坏数百毫秒）。高频采样（200~500ms）下离线从站会持续霸占 RS485 总线互斥锁，导致 Core 0 `set_relay` 写寄存器频繁等待 `MODBUS_BUS_LOCK_TIMEOUT_MS`（1000ms）超时失败，同时浪费帧间延时（涉及 `AGENTS.md` 不变量 #1、#6）。

## 2. 现状与约束分析
- **排查链路**：代码审计 `components/modbus_rtu/modbus_rtu.c::modbus_read_registers` 与 `modbus_poll_all`，并在宿主机 C 测试套件编译真实 `modbus_rtu.c` 硬件路径验证。
- **核心瓶颈**：`s_dev_list[]` 仅维护 `err_cnt` 和 `online`，`err_cnt >= 5` 置离线后缺少跳过轮询的退避计数与恢复探测机制；同时公共头文件 `components/modbus_rtu/include/modbus_rtu.h` 中的 `modbus_dev_t` ABI 需保持稳定不变。

## 3. 解决方案与设计依据
- **核心改动思路**：
  1. 在 `components/modbus_rtu/modbus_rtu.c` 内部新增静态平行数组 `s_dev_backoff[MODBUS_DEV_COUNT]`（记录 `skip_remaining` 与 `backoff_cycles`），不修改 `modbus_dev_t` 公共结构体 ABI。
  2. 在 `modbus_rtu_init()` 中重置各从站 `err_cnt`、`online`、`val1`/`val2` 与 `s_dev_backoff`。
  3. 在 `modbus_poll_all()` 硬件 RS485 路径中：`skip_remaining > 0` 时递减并直接 `continue`（同时跳过 `modbus_read_registers()` 与末尾 `vTaskDelay(pdMS_TO_TICKS(50))`）；连续失败 `err_cnt >= 5`（饱和保护至 `UINT16_MAX`）后按指数步长 `2 -> 4 -> 8 -> 16` 周期设置退避；到期探测返回 `ESP_OK` 立即清零退避恢复正常轮询。
  4. 在 `tests/host_c/esp_idf_shim.{h,c}` 中新增 `shim_uart_tx_count()` 与 `shim_uart_reset()`，在 `tests/host_c/test_host_runner.c` 新增第 15 组 C 单测 `test_modbus_offline_backoff_and_recovery()`。
- **设计依据**：离线从站进入指数退避后，绝大部分周期不再请求 `s_bus_mutex` 或等待 UART 超时，立即把总线让给在线从站与下行 `set_relay` 控制指令；上限 16 周期保证从站重新上电后仍能自动探测恢复。
- **备选方案与取舍（Why Not）**：未把退避字段直接加入 `modbus_dev_t`，避免改动公共头文件 ABI；未在 `SIMULATE_SENSOR` 路径引入人工退避，保持 Wokwi 仿真遥测行为零变化。
- **兼容性与不变量核对**：守住不变量 #1（降低 `sensor_poll` 阻塞）、#6（保持 `SIMULATE_SENSOR` / `quality_mask` / CRC16 协议兼容）；已同步更新 `ai-workflow/STATES.md`。

## 4. 前后效果与数据对比
| 维度 / 指标 | 改动前 (Before) | 改动后 (After) | 数据来源 / 验证条件 |
|---|---|---|---|
| 离线从站持续轮询行为 | `err_cnt >= 5` 后仍每周期发 UART 帧并执行 `50ms` 延时 | 连续失败 5 次后按 `2 -> 4 -> 8 -> 16` 周期跳过 UART 发送与 `50ms` 延时 | `test_host_runner.c::test_modbus_offline_backoff_and_recovery` |
| 单从站恢复行为 | 仅靠固定每周期重试 | 到期探测成功立即清零退避恢复每周期轮询，其余离线从站继续退避 | `test_host_runner.c::test_modbus_offline_backoff_and_recovery` |
| 宿主机 C 单测覆盖 | 14 组 C 单测（32/32 Python unittest） | 15 组 C 单测（32/32 Python unittest，`-Wall -Wextra -Werror` 零警告） | `python -m unittest discover -s tests -v` |
| 固件体积（默认配置） | `0x16c920` bytes（43% free） | `0x16c950` bytes（43% free，+48B，零新增警告） | `idf.py build` |

## 5. 验证证据与防回归
- **守护测试**：`tests/test_c_host_suite.py::TestHostCSuite::test_compile_and_run_c_storage_and_modbus`（新增第 15 组 `test_modbus_offline_backoff_and_recovery`）
- **交付验证**：`python -m unittest discover -s tests -v`（`32/32 PASS`） / `idf.py build`（`PASS`，零新增警告）
- **衍生沉淀**：无
