# 建立宿主机 C 源码单测桩与 GitHub Actions 离线门禁

- **日期**：2026-11-29
- **类型**：`feature`
- **关联任务**：`.ai-tasks/20261129-m1-host-c-tests/task.md`（`specs/v1.1/tasks.md` Task `1`, `1.1`, `1.2`, `1.3`）
- **涉及模块/文件**：`tests/host_c/esp_idf_shim.h`、`tests/host_c/esp_idf_shim.c`、`tests/host_c/test_host_runner.c`、`tests/test_c_host_suite.py`、`.github/workflows/ci.yml`
- **标签**：`#testing` `#ci` `#edge-storage` `#modbus-rtu`

## 1. 问题 / 需求背景
- **目标**：在宿主机直接编译运行原样 `components/edge_storage/edge_storage.c` 与 `components/modbus_rtu/modbus_rtu.c`（`modbus_crc16`），并建立零外网依赖的 GitHub Actions CI 门禁与 M1 固件基线。
- **必要性**：v1.0 的 `tests/test_cache_ring_recovery.py` 仅用 Python 重写逻辑模型，无法直接校验真实 C 源码与 NOR Flash 位编程约束（`AGENTS.md` 不变量 #2, #6）；同时仓库缺少自动化单测与 `idf.py build` 门禁。

## 2. 现状与约束分析
- **既有覆盖**：`tests/test_cache_ring_recovery.py`、`tests/test_dual_channel_payload.py`、`tests/test_ai_workflow_sync.py` 共 15 条 Python 用例，均不执行固件 C 代码。
- **编译与环境约束**：`edge_storage.c` 依赖 `esp_partition_*`、`esp_rom_crc32_le`、`nvs_*` 与 FreeRTOS 互斥锁；`modbus_rtu.c` 依赖 `driver/uart.h` 与 `sdkconfig.h`。开发机 Windows 未安装原生 `gcc`/`clang`/`cc`，需由 CI `ubuntu-latest` 或后续本机安装编译器后执行 C 编译测试。

## 3. 解决方案与设计依据
- **核心改动思路**：
  1. 在 `tests/host_c/esp_idf_shim.{h,c}` 中实现 1MB `cache` + 1MB `syslog` 内存 NOR Flash 仿真（严格校验 `1 -> 0` 位编程，检测非法 `0 -> 1` 写并计数）、CRC32-LE、NVS 内存桩与 FreeRTOS 互斥锁桩。
  2. 在 `tests/host_c/test_host_runner.c` 中直接链接原样 `edge_storage.c` 与 `modbus_rtu.c`，覆盖 `1 -> 0` 位清零 `ack`、环形回绕与冷启动恢复、满环判空、NVS 变化提交保护与 `modbus_crc16` 基准向量。
  3. 在 `tests/test_c_host_suite.py` 中通过临时转发头文件目录实现零固件源码入侵编译，未检出宿主机 C 编译器时明确报错。
  4. 新增 `.github/workflows/ci.yml`，串行执行 `python -m unittest discover -s tests -v` 与 `espressif/idf:v5.4.4` 容器 `idf.py reconfigure build size`（预留 `sdkconfig.defaults.prod` 条件构建）。
- **备选方案与取舍（Why Not）**：未采用 IDF Linux target（不支持 Windows）或真机 Unity（依赖硬件无法作为离线门禁）。
- **兼容性与不变量核对**：零固件源码修改，`AGENTS.md` 不变量 #2/#6 保持不变；`STATES.md` 无需同步。

## 4. 前后效果与数据对比
| 维度 / 指标 | 改动前 (Before) | 改动后 (After) | 数据来源 / 验证条件 |
|---|---|---|---|
| 宿主机 C 源码直测能力 | 无（仅 Python 逻辑模型） | 覆盖 `edge_storage.c` + `modbus_crc16` 5 组 C 用例 | `tests/test_c_host_suite.py`（本机无编译器报缺省错，待 CI 运行） |
| 既有 Python 单测 | 15/15 PASS | 15/15 PASS | `python -m unittest discover -s tests -v` |
| 固件体积（`esp32_s3_edge_gateway.bin`） | `0x163ab0` B（`44%` free） | `0x163ab0` B（`44%` free） | `idf.py build size`（0 errors/0 new warnings） |
| RAM 占用（DIRAM / IRAM） | — | DIRAM `57.78%`（余 `144,277` B）/ IRAM `99.99%` | `idf.py size`（M1 基线） |

## 5. 验证证据与防回归
- **守护测试**：`tests/test_c_host_suite.py::TestHostCSuite::test_compile_and_run_c_storage_and_modbus`（新增）；既有 15 条 Python 用例全绿。
- **交付验证**：`idf.py build size`（`PASS`）；`ci.yml` YAML 校验（`PASS`）；本机 C 编译实跑因缺少编译器 `NOT_RUN`（用户已确认风险豁免）。
- **衍生沉淀**：无。
