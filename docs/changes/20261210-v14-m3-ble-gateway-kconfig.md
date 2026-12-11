# 实现 NimBLE LE SC-Only 安全传输组件与 BLE 共存叠加层配置 (v1.4 M3 3.1/3.2)

- **日期**：2026-12-10
- **类型**：`feature`
- **关联任务**：`.ai-tasks/20261210-v14-m3-ble-gateway-kconfig/task.md`（`specs/v1.4/tasks.md` `3.1`, `3.2`）
- **涉及模块/文件**：`components/ble_gateway/{CMakeLists.txt,include/ble_gateway.h,ble_gatt_svr.c,ble_gateway.c}`、`main/Kconfig.projbuild`、`sdkconfig.defaults.ble`、`main/CMakeLists.txt`、`ai-workflow/STATES.md`
- **标签**：`#ble` `#nimble` `#security` `#gatt` `#coexistence`

## 1. 问题 / 需求背景
- **现象或目标**：在 M2 冻结纯 C11 协议与事务核心（`ble_prov_core` / `prov_txn`）之后，需要基于 ESP-IDF 原生 NimBLE 落地低耦合的 `ble_gateway` 安全传输层、双自定义 GATT 服务、Core 0 异步发送任务与禁用桩，并通过独立 Kconfig 与 `sdkconfig.defaults.ble` 叠加层实现 Wi-Fi/BLE 共存构建且保证默认 Wokwi 配置零回归。
- **为何判定为问题 / 必要性**：工业现场无网排障与动态配网涉及 Wi-Fi 密码与运维控制指令，必须通过 LE SC-Only + 一次性动态 Passkey 防止未认证访问，同时守住 `AGENTS.md` 不变量 #1（双核隔离与 TWDT 喂狗）、#5（OTA 防变砖边界）与 #6（Wokwi 默认配置及 `SPIRAM_IGNORE_NOTFOUND=y`）。

## 2. 现状与约束分析
- **架构边界约束**：`ble_gateway` 必须仅依赖 ESP-IDF 系统组件（`bt`/`json`/`freertos`/`esp_timer`/`esp_system`/`heap`/`log`），严禁反向依赖 `net_mqtt`、`edge_storage`、`gateway_ui` 或 `main/`；业务处理通过回调注入。
- **安全与并发约束**：ESP-IDF v5.4.4 原生 NimBLE 支持 `CONFIG_BT_NIMBLE_SM_SC_ONLY=1` 与 `DISPLAY_ONLY` + `ble_sm_inject_io()`；ATT MTU 默认可能维持 23B（有效 Notify 仅 20B），且业务任务（`cmd_task`/`prov_worker`）严禁直调 NimBLE API，需经由 Core 0 `ble_tx` 异步校验 `(conn_handle, conn_gen)`、CCCD 与实测 `ble_att_mtu - 3` 后发送。

## 3. 解决方案与设计依据
- **核心改动思路**：
  1. `components/ble_gateway/ble_gatt_svr.c` 注册双 128-bit GATT 服务（Provisioning：`Prov Write`/`Prov Status`；Telemetry & Ops：`Device Status`/`Ops Command`/`Ops Ack`/`Ops Result` Long Read `<= 1KB`），支持 Long Write/Read，超长返 `BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN`，队满返 `BLE_ATT_ERR_INSUFFICIENT_RES`，严禁日志打印 `Prov Write` 原文。
  2. `components/ble_gateway/ble_gateway.c` 实现启动内部连续堆门限检查（`< CONFIG_GATEWAY_BLE_MIN_INTERNAL_BLOCK_KB` 时跳过不 abort）、LE SC-Only（`DISPLAY_ONLY` + `esp_random()` 一次性 6 位 Passkey + `PHYSICAL`/`REMOTE` 窗口权限矩阵 + `REMOTE -> PHYSICAL` 单向升级 + `ble_gateway_unpair_all()`）、连接代次 `conn_gen`、主动 MTU Exchange（247B）与低 MTU 防截断降级、Core 0 `ble_tx` 任务（200ms 分片喂 TWDT 20s）与 `ble_gateway_wait_notify_tx()`；`CONFIG_GATEWAY_BLE_ENABLE=n` 编译为零开销桩函数。
  3. `main/Kconfig.projbuild` 新增 `BLE Provisioning & GATT Service Configuration` 子菜单（`CONFIG_GATEWAY_BLE_ENABLE` 默认 `n` 且 `depends on GATEWAY_UI_ENABLE`，无静态 Passkey 项）；新增 `sdkconfig.defaults.ble`（Core 0 固定、`MAX_CONNECTIONS=1`、`SM_SC_ONLY=1`、`NVS_PERSIST=y`、`MAX_BONDS=2`、`ESP_COEX_SW_COEXIST_ENABLE=y`、`SPIRAM_IGNORE_NOTFOUND=y`）；`main/CMakeLists.txt` 注册 `prov_txn.c` 与 `REQUIRES ble_gateway`。
- **备选方案与取舍（Why Not）**：放弃将 BLE 选项直接写入 `sdkconfig.defaults`，改用独立叠加层 `sdkconfig.defaults.ble`，避免影响不支持 ESP32-S3 BLE 射频的 Wokwi 默认仿真基线；协议栈层追加 `CONFIG_BT_NIMBLE_SM_SC_ONLY=1` 与应用层 `ENC_CHANGE` 校验形成双保险。
- **兼容性与不变量核对**：守住不变量 #1/#5/#6；根目录 `sdkconfig` 未被覆盖；`ai-workflow/STATES.md` 已同步登记 `ble_gateway` 与 `prov_txn`。

## 4. 前后效果与数据对比
| 维度 / 指标 | 改动前 (Before) | 改动后 (After) | 数据来源 / 验证条件 |
|---|---|---|---|
| `default` 固件体积 (`CONFIG_GATEWAY_BLE_ENABLE=n`) | `0x16d5f0` 字节（43% 空闲） | `0x16d5d0` 字节（43% 空闲，零额外开销） | `idf.py build`（exit 0，零新增警告） |
| `default + ble` 固件体积 (`build_ble/`) | 无 BLE 构建配置 | `0x16f080` 字节（43% 空闲），`SM_SC_ONLY=1` 与共存项全生效 | `SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.ble" idf.py -B build_ble -D SDKCONFIG=build_ble/sdkconfig build` |
| 宿主机全量单测 | 32/32 PASS | 32/32 PASS（含 18 组 C 单测与 `STATES.md` 同步守护） | `python -m unittest discover -s tests -v` |

## 5. 验证证据与防回归
- **守护测试**：`tests/test_c_host_suite.py`（`ble_prov_core` / `prov_txn` 纯 C11 单测）、`tests/test_ai_workflow_sync.py::TestAiWorkflowSync::test_states_guard_tests_and_owners_exist`
- **交付验证**：宿主机全量单测 `PASS:UNIT`（32/32）；`default` 与 `default + ble` 双配置 `idf.py build` `PASS:BUILD`（零新增警告）；真机配对与 GATT 交互归口至 `4.4` Checkpoint 验收。
- **衍生沉淀**：无（通用规则已在 `STATES.md` 同步登记）。
