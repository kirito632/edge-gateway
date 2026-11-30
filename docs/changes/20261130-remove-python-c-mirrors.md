# 宿主机测试去重：迁移残余 Python 仿写用例至 C 套件并配置本机 gcc

- **日期**：2026-11-30
- **类型**：`feature`
- **关联任务**：`ad-hoc`
- **涉及模块/文件**：`tests/host_c/esp_idf_shim.h`、`tests/host_c/esp_idf_shim.c`、`tests/host_c/test_host_runner.c`、`tests/test_cache_ring_recovery.py`（已删）、`tests/test_modbus_protocol.py`、`tests/test_dual_channel_payload.py`、`ai-workflow/MEMORY.md`、`ai-workflow/STATES.md`
- **标签**：`#host-test` `#c-shim` `#modbus` `#edge-storage`

## 1. 问题 / 需求背景
- **现象或目标**：在引入宿主机 C 编译测试框架（`tests/test_c_host_suite.py`）前，仓库中存在用 Python 仿写 `edge_storage.c` 与 `modbus_rtu.c` 逻辑的测试；同时本机 Windows 虽已安装 `D:\w64devkit\w64devkit\bin\gcc.exe` 但未加入 `PATH`。需要将 Python 仿写 C 测试中 C 套件尚未覆盖的场景补入真实 C 测试，再清理重复的 Python 仿写代码，并核对 CI 报错 `test_host_runner.c:120` 的当前状态。
- **为何判定为问题 / 必要性**：Python 仿写模型与真实 C 源码长期并存会导致双重维护与语义漂移；本机缺失 `gcc` PATH 也会导致 `python -m unittest discover -s tests -v` 默认失败。

## 2. 现状与约束分析
- **核对链路**：
  1. 核对 `git show 8e28fca:tests/host_c/test_host_runner.c` 与当前 `HEAD`（`7602a90`），确认 `test_host_runner.c:120` 的断言公式已在 `9ed6ad6` 修复并通过（`push_cnt - (2U * per_sector) - 10U`）。
  2. 逐一比对 Python 测试与 `test_host_runner.c` 覆盖面：`test_cache_ring_recovery.py` 中的 `test_partial_ack_then_wraparound_power_loss` 以及 `test_modbus_protocol.py` 中基于帧解析的 3 个 `modbus_read_registers()` 场景（正常 2 寄存器响应、5 字节异常帧、坏 CRC 异常帧）在 C 套件中尚未覆盖。
  3. `test_dual_channel_payload.py` 对应 `main/app_main.c`（尚未接入 C 宿主测试），`test_modbus_protocol.py::test_kconfig_defaults_and_diagram_alignment` 为静态硬件/配置对齐检查，均无 C 测试重复。

## 3. 解决方案与设计依据
- **核心改动思路**：
  1. 将 `D:\w64devkit\w64devkit\bin` 添加至 Windows 用户 `Path`，使本机可直接执行 `test_c_host_suite.py`。
  2. 在 `tests/host_c/esp_idf_shim.c` 新增 `shim_uart_set_rx()` 与 `uart_read_bytes()` 缓冲注入，在 `test_host_runner.c` 新增 `test_cache_partial_ack_then_wraparound_power_loss` 与 `test_modbus_read_registers_frames`（直接测试真实 `modbus_read_registers()`）。
  3. 删除 `tests/test_cache_ring_recovery.py`，移除 `tests/test_modbus_protocol.py` 中的 Python 仿写代码仅保留静态配置对齐检查，将 `tests/test_dual_channel_payload.py` 解耦为轻量 `_FifoCacheStub`，并同步更新 `ai-workflow/MEMORY.md` 与 `ai-workflow/STATES.md`。
- **备选方案与取舍（Why Not）**：未一并删除 `test_dual_channel_payload.py` 与 `test_kconfig_defaults_and_diagram_alignment`，因为 `app_main.c` 尚未接入 C 宿主套件，且静态 `Kconfig`/`diagram.json` 对齐检查无法由 C 单测替代。
- **兼容性与不变量核对**：未修改 `main/` 与 `components/` 固件源码；`STATES.md` 与 `MEMORY.md` 已同步更新并通过 `test_ai_workflow_sync.py`。

## 4. 前后效果与数据对比
| 维度 / 指标 | 改动前 (Before) | 改动后 (After) | 数据来源 / 验证条件 |
|---|---|---|---|
| 宿主机 C 测试组数 | 10 组（不含 `modbus_read_registers` 帧解析与部分 ACK 回绕） | 12 组（含真实 `modbus_read_registers` 与部分 ACK 回绕） | `tests/host_c/test_host_runner.c`（`-Wall -Wextra -Werror`） |
| Python 仿写 C 代码 | `edge_storage.c` v2 与 `modbus_rtu.c` 存在 Python 仿写 | 已清除，仅保留 `app_main` 路由模型与静态配置检查 | `python -m unittest discover -s tests -v`（12/12 `OK`） |

## 5. 验证证据与防回归
- **守护测试**：`tests/test_c_host_suite.py::TestHostCSuite::test_compile_and_run_c_storage_and_modbus`（更新）、`tests/test_ai_workflow_sync.py`（既有）
- **交付验证**：`python -m unittest discover -s tests -v`（`PASS`，12 tests in 1.861s，含 `w64devkit` `gcc` 编译运行 C 套件）
- **衍生沉淀**：更新 `ai-workflow/MEMORY.md` 与 `ai-workflow/STATES.md` 索引指向 `tests/test_c_host_suite.py`
