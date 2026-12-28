# 实现独立 `"gw_net"` 原子网络存储与 `net_mqtt` 切换握手/上行闸门

- **日期**：2026-12-10
- **类型**：`feature`
- **关联任务**：`.ai-tasks/20261210-v14-m1-netcfg-handshake/task.md`（`specs/v1.4/tasks.md` `1.1`, `1.2`）
- **涉及模块/文件**：`components/edge_storage/include/edge_storage.h`、`components/edge_storage/edge_config.c`、`components/net_mqtt/include/net_mqtt.h`、`components/net_mqtt/net_mqtt.c`、`main/app_main.c`、`tests/host_c/esp_idf_shim.{h,c}`、`tests/host_c/test_host_runner.c`、`ai-workflow/STATES.md`
- **标签**：`#v1.4` `#nvs` `#net_mqtt` `#provisioning` `#twdt`

## 1. 问题 / 需求背景
- **目标**：为 `v1.4` 动态配网奠定无损存储与安全切换底座——将 Wi-Fi/MQTT 凭据独立原子持久化于 NVS `"gw_net"`，并在 `net_mqtt` 层提供 `WIFI_STORAGE_RAM`、试连期上行闸门、显式 Wi-Fi/MQTT 切换握手与 `tx_id` 事件隔离。
- **必要性**：基线网络凭据编译期硬编码且 `esp_wifi_init()` 默认使用 `WIFI_STORAGE_FLASH`，直接试连会把未验证凭据写入 `nvs.net80211`；`factory_reset` 会整体擦除 `"gw_cfg"`；且试连期若放行业务上行，离线缓存会在未验证 Broker 收到 PUBACK 后被 `edge_cache_ack()` 永久删除（违背 `AGENTS.md` 不变量 #3、#4）。

## 2. 现状与约束分析
- **约束核对**：核对 `net_mqtt.c::wifi_event_handler` 确认 `WIFI_EVENT_STA_DISCONNECTED` 不携带事务 ID 且原逻辑无条件重连；核对 ESP-IDF v5.4.4 `esp_wifi_types_generic.h`、`mqtt_client.h` 与 `esp_tls_errors.h` 枚举值；核对 `tests/host_c/esp_idf_shim.c` 缺少 `nvs_get_blob`/`nvs_set_blob` 宿主机模拟。
- **核心瓶颈**：若在 MQTT 回调中销毁客户端或未与发布任务互斥将引发野指针/死锁；Wi-Fi 断开事件与旧 MQTT 客户端迟到事件若不显式隔离，会污染新配网事务诊断结果。

## 3. 解决方案与设计依据
- **核心改动思路**：
  1. `edge_storage.h` / `edge_config.c` 新增零隐式填充版本化结构体 `gateway_net_config_t`（`_Static_assert(offsetof(..., crc32) == 304)`、`_Static_assert(sizeof(...) == 308)`）与 `edge_net_config_load/save/reset()`，在 `"gw_net"/"net_cfg"` 原子 Blob 读写；构造前 `memset(0)` 规范化，无变更跳过 `nvs_commit()`；`edge_config_reset()` 仅清 `"gw_cfg"` 保留 `"gw_net"`；日志零密码明文。
  2. `net_mqtt.c` 在 `net_mqtt_start()` 中显式调用 `esp_wifi_set_storage(WIFI_STORAGE_RAM)`；新增 `net_mqtt_set_uplink_gate()`（关闸时 `net_mqtt_is_connected()`/`net_mqtt_has_broker_ack()` 返回 `false`、中止在途 PUBACK、丢弃 `MQTT_EVENT_DATA`，SUBSCRIBE/SUBACK 照常）；新增 `net_mqtt_reconfigure()` 5 步握手（`s_switching` 抑制重连 → 任务上下文持 `s_pub_mutex`/`s_net_cfg_mutex` 安全分离并 `stop+destroy` 旧客户端 → `esp_wifi_disconnect()` 并 `200ms` 分片等待消费且喂 TWDT → 更新快照与 `s_tx_id` 并 `esp_wifi_set_config()` → 清 `s_switching` 重连，按 `handler_args == s_tx_id` 过滤旧 MQTT 事件）及 `net_mqtt_get_link_diag()` 错误码映射。
  3. `app_main.c` 启动时优先 `edge_net_config_load()`，缺失或损坏时无缝回退编译默认参数。
- **备选方案与取舍（Why Not）**：放弃将网络凭据放入 `"gw_cfg"` 或拆为多键存储，避免 `factory_reset` 导致设备失联及多键写入断电撕裂；放弃在 `WIFI_STORAGE_FLASH` 上试连，确保 `"gw_net"` 为唯一持久化可信源。
- **兼容性与不变量核对**：`gateway_config_t` 与 `"gw_cfg"` ABI 零改动；满足 `AGENTS.md` 不变量 #1（`<= 500ms` 分片喂狗）、#3（变化才提交）、#4（关闸期零 PUBACK/零缓存误删）、#6（配置对齐）；`ai-workflow/STATES.md` 已同步更新。

## 4. 前后效果与数据对比
| 维度 / 指标 | 改动前 (Before) | 改动后 (After) | 数据来源 / 验证条件 |
|---|---|---|---|
| 网络凭据持久化 | 仅编译期默认宏；Wi-Fi 驱动默认落盘 `nvs.net80211` | 独立 `"gw_net"/"net_cfg"` 308B CRC32 原子 Blob + `WIFI_STORAGE_RAM` | `test_c_host_suite.py`（16 组全绿） |
| `factory_reset` 隔离 | 仅含 `"gw_cfg"` 业务参数 | 清 `"gw_cfg"` 同时保留 `"gw_net"` 与 `"gw_sys"/"boot_id"` | `test_host_runner.c::test_net_config_atomic_blob_and_isolation` |
| 试连隔离与切换握手 | 无上行闸门、无运行时重配接口 | 支持上行闸门、5 步显式切换握手与 `tx_id` 事件隔离 | `idf.py build`（`0x16d600` bytes，43% free，修改文件零警告） |

## 5. 验证证据与防回归
- **守护测试**：`tests/test_c_host_suite.py::TestHostCSuite::test_compile_and_run_c_storage_and_modbus`（新增第 16 组 `test_net_config_atomic_blob_and_isolation` 及 `esp_idf_shim` NVS Blob 模拟）、`tests/test_ai_workflow_sync.py`（6/6 ok）。
- **交付验证**：`python -m unittest discover -s tests -v`（32/32 `PASS`）、`idf.py build`（exit 0，`PASS`，零新增警告）、Wokwi 仿真冷启动默认回退与 `factory_reset` 在线回归（`MANUAL`，归口 `1.3 Checkpoint`）。
- **衍生沉淀**：无（MinGW 非 ASCII `TEMP` 路径问题属本地宿主机环境现象，暂不写入项目级 `pitfalls/`）。
