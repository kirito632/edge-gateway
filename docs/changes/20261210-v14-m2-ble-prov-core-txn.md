# 实现纯 C11 `ble_prov_core` 协议核心与 `prov_txn` 配网事务状态机

- **日期**：2026-12-10
- **类型**：`feature`
- **关联任务**：`.ai-tasks/20261210-v14-m2-ble-prov-core-txn/task.md`（`specs/v1.4/tasks.md` `2.1`, `2.2`）
- **涉及模块/文件**：`components/ble_gateway/include/ble_prov_core.h`、`components/ble_gateway/ble_prov_core.c`、`main/prov_txn.h`、`main/prov_txn.c`、`tests/test_c_host_suite.py`、`tests/host_c/test_host_runner.c`
- **标签**：`#v1.4` `#ble` `#cjson` `#state-machine` `#host-test`

## 1. 问题 / 需求背景
- **目标**：在接入 ESP-IDF NimBLE 传输层前，先落地两个零 NimBLE/ESP-IDF 依赖的纯 C11 核心模块（`ble_prov_core` 与 `prov_txn`），并将两者的协议解析、权限/互斥判定、状态跃迁与低 MTU 防截断逻辑全量纳入宿主机 C 单测。
- **必要性**：将复杂解析、WPA/URI 边界与两阶段回滚状态机从蓝牙射频与 RTOS 环境中解耦，消除协议解析漏洞（重复键/未知键/静默截断）与事务竞态缺陷，守住 `v1.4` 零循环依赖边界与 `AGENTS.md` 不变量 #4、#6。

## 2. 现状与约束分析
- **约束核对**：核对本机 ESP-IDF v5.4.4 `components/json/cJSON/cJSON.c` 可直接编入宿主机 C 单测；第三方 `cJSON.c` 需单独编为 `.o` 以避免第三方告警误伤我方 `-std=c11 -Wall -Wextra -Werror` 严格门禁。
- **核心边界**：`cJSON` 本身不拒绝重复键；ATT MTU 协商失败时（23B）有效 Notify 仅 20B，任何超过 `eff_mtu` 的 JSON 绝不能静默截断。

## 3. 解决方案与设计依据
- **核心改动思路**：
  1. `ble_prov_core.{h,c}`：复用 `cJSON_ParseWithLengthOpts` 拒绝尾部脏字符与嵌入 NUL，遍历 `child` 链表递归拒绝重复键，拒绝未知键与非布尔 `force_save`；实现 WPA `ssid`（1..32B UTF-8 无控制字符）、`pass`（空 / 8..63 可打印 ASCII / 64 位 hex）、MQTT URI（`mqtt/mqtts/ws/wss`、支持 `tls_only`、端口 `1..65535`、IPv6 字面量、拒 userinfo 与空白）校验；实现 `ble_notify_sched_t` 周期覆写合并限流 + 关键事件穿透队列及 `ble_prov_format_status_notify()` 低 MTU 23B（`<= 20B` 合法 JSON）降级选型。
  2. `prov_txn.{h,c}`：实现 `IDLE → VALIDATING → TRIAL_CONNECTING → MQTT_VERIFIED → COMMIT` / `FORCE_COMMIT` / `ROLLBACK → RECOVERING → IDLE` 状态机、单调 `tx_id` 与部分更新配置快照合并、集中判定前置互斥（`PROV_BUSY`、`OTA_PENDING_VERIFY`、`OTA_IN_PROGRESS`、`SIM_OFFLINE`）与窗口权限（`WINDOW_REQUIRED`、`PHYSICAL_WINDOW_REQUIRED`）、对齐 `design.md §2.3.4` 唯一错误码表与 `prov_txn_format_status_json()` 低 MTU（`<= 15B` 合法 JSON）防截断序列化。
  3. `tests/test_c_host_suite.py` & `tests/host_c/test_host_runner.c`：严格从 `$IDF_PATH/components/json/cJSON` 编入 `cJSON.c`（`IDF_PATH` 缺失时明确失败），编入 `ble_prov_core.c` 与 `prov_txn.c`，新增第 17、18 组宿主机单测。
- **备选方案与取舍（Why Not）**：放弃手写 `strstr`/`sscanf` 解析 JSON 与在宿主机 mock `cJSON`，复用与固件同源的 ESP-IDF `cJSON.c` 确保解析行为 100% 一致；低 MTU 23B 下采用 `<= 20B` 合法精简 JSON 而非自定义二进制，兼顾解析器统一与 nRF Connect 可读性。
- **兼容性与不变量核对**：纯新增纯 C11 模块，暂未接入 `main/CMakeLists.txt`（留待 M3 3.2 随 `ble_gateway` 接入固件并同步 `STATES.md`），现有 16 组宿主机 C 用例零回归。

## 4. 前后效果与数据对比
| 维度 / 指标 | 改动前 (Before) | 改动后 (After) | 数据来源 / 验证条件 |
|---|---|---|---|
| 配网协议解析与校验 | 无 | 复用 `cJSON` 严格解析 + WPA/URI 校验 + Notify 合并限流 + 23B MTU 防截断 | `test_host_runner.c::test_ble_prov_core_json_wpa_uri_mtu_and_sched` |
| 配网事务状态机 | 无 | 完整 8 态状态机 + 前置互斥/窗口权限 + `ROLLBACK → RECOVERING` + `NVS_COMMIT_FAILED` 回滚 | `test_host_runner.c::test_prov_txn_state_machine_and_mutex` |
| 宿主机 C 单测覆盖 | 16 组 C 用例 | 18 组 C 用例，`-std=c11 -Wall -Wextra -Werror` 零警告 | `python -m unittest discover -s tests -v`（32/32 ok） |

## 5. 验证证据与防回归
- **守护测试**：`tests/test_c_host_suite.py::TestHostCSuite::test_compile_and_run_c_storage_and_modbus`（新增第 17、18 组 C 单测，并在实施中实测捕获修正 `prov_txn` 低 MTU 21B → 15B 越界边界）。
- **交付验证**：设置 `IDF_PATH` 运行 `python -m unittest discover -s tests -v`（32/32 `PASS`）；清除 `IDF_PATH` 验证明确报错失败（`PASS`）。
- **衍生沉淀**：无。
