# 解除 edge_storage 对 app_update 的反向依赖并完成 M1 收口

- **日期**：2026-12-01
- **类型**：`feature`
- **关联任务**：`.ai-tasks/20261201-m1-ota-decouple/task.md`（`specs/v1.2/tasks.md` `1.4`, `1.5`）
- **涉及模块/文件**：`components/edge_storage/include/edge_storage.h`、`components/edge_storage/edge_storage.c`、`components/edge_storage/CMakeLists.txt`、`main/app_main.c`、`tests/host_c/test_host_runner.c`、`ai-workflow/STATES.md`
- **标签**：`#edge_storage` `#edge_ota` `#decoupling` `#v1.2`

## 1. 问题 / 需求背景
- **现象或目标**：`edge_storage.c` 原先直接 `#include "esp_ota_ops.h"` 并在 `CMakeLists.txt` 中 `REQUIRES app_update`，仅用于 `is_ota_pending_verify()` 判断是否允许切换 v3 紧凑缓存格式。按 `v1.2` 任务 `1.4`、`1.5` 消除底层存储对 OTA 组件的反向依赖，并完成 M1 双配置构建与宿主机回归收口。
- **为何判定为问题 / 必要性**：底层存储层感知 OTA 生命周期打破了分层单向依赖，并迫使宿主机单测桩额外模拟 `esp_ota_ops.h`。

## 2. 现状与约束分析
- **排查链路**：核对 `edge_ota.h` 已暴露 `edge_ota_is_pending_verify()`，且 `main/app_main.c` 在 `edge_storage_init()` 与 `check_ota_self_test()` 中掌握完整的 OTA 自检生命周期；`test_host_runner.c::test_cache_v2_to_v3_upgrade_and_pending_verify_guard()` 此前通过 `shim_set_ota_pending_verify()` 驱动状态。
- **核心约束**：必须守住 `AGENTS.md` 不变量 #2 与 #5——OTA 处于 `PENDING_VERIFY` 期间禁止切换至 v3 格式，待 v2 排空且固件确认有效后才在下一扇区边界升级 v3。

## 3. 解决方案与设计依据
- **核心改动思路**：
  1. 在 `edge_storage.h` 新增 `void edge_storage_set_ota_pending_verify(bool pending);`。
  2. 从 `edge_storage.c` 移除 `#include "esp_ota_ops.h"` 与 `is_ota_pending_verify()`，改用受 `s_flash_mutex` 保护的 `s_ota_pending_verify`（默认 `false`）；从 `components/edge_storage/CMakeLists.txt` 移除 `app_update`。
  3. 在 `main/app_main.c` 启动时于 `edge_storage_init()` 前注入 `edge_ota_is_pending_verify()`，并在 `check_ota_self_test()` 确认 `edge_ota_confirm_valid() == ESP_OK` 后注入 `false`。
  4. 更新 `test_host_runner.c` 直接调用 `edge_storage_set_ota_pending_verify(true/false)` 覆盖注入态。
- **备选方案与取舍（Why Not）**：未将 `s_ota_pending_verify` 默认值设为 `true`，避免既有非 OTA 宿主机 v3 用例必须额外显式清零；由 `app_main` 在 `edge_storage_init()` 前显式注入可保证固件启动语义等价。
- **兼容性与不变量核对**：Flash 二进制格式、v2/v3 升级条件与防回滚保护语义 100% 不变；`ai-workflow/STATES.md` 已同步。

## 4. 前后效果与数据对比
| 维度 / 指标 | 改动前 (Before) | 改动后 (After) | 数据来源 / 验证条件 |
|---|---|---|---|
| `edge_storage` 组件依赖 | `REQUIRES ... app_update` | 移除 `app_update`，零 OTA 反向依赖 | `components/edge_storage/CMakeLists.txt` |
| 宿主机 C/Python 单测 | 23/23 通过（依赖 shim OTA 桩） | 23/23 通过（直接测试注入 API） | `python -m unittest discover -s tests -v`（ASCII `TEMP`） |
| 双配置固件构建 | 默认配置构建通过 | 默认（`0x16bfa0` bytes）+ 生产签名（`0x171000` bytes）均零新增警告 | `idf.py build` & `sdkconfig.defaults.prod` |

## 5. 验证证据与防回归
- **守护测试**：`tests/host_c/test_host_runner.c::test_cache_v2_to_v3_upgrade_and_pending_verify_guard`、`tests/test_c_host_suite.py`
- **交付验证**：`unittest`（23/23 `PASS`）、默认与生产双配置 `idf.py build`（`PASS`）
- **衍生沉淀**：无
