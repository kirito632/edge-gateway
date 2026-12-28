# 完成 v1.5 存储回绕/控制面加固、私有 MQTT 认证、PSRAM/Coredump 诊断与文档对齐

- **日期**：2026-12-24
- **类型**：`feature` | `bugfix` | `perf`
- **关联任务**：`specs/v1.5/tasks.md`（Tasks `1.1`–`4.2`）
- **涉及模块/文件**：`components/edge_storage/`、`components/ble_gateway/`、`components/net_mqtt/`、`components/modbus_rtu/`、`components/gateway_ui/`、`main/`、`sdkconfig.defaults*`、`.github/workflows/ci.yml`、`tests/`、`README.md`、`docs/`、`ai-workflow/`
- **标签**：`#v1.5` `#nor-flash` `#ble-provisioning` `#cmd-auth` `#mqtt-auth` `#psram` `#coredump` `#wokwi`

## 1. 问题 / 需求背景
- **现象或目标**：在 `v1.4` 审计后，需根治 4 类关键缺陷与生产短板：① `edge_storage` v3 坏槽作废魔数错配导致 `pending_cnt` 双重扣减、冷启动缺坏首槽保护与 32 位 `seq_id` 回绕比较缺陷；② 宿主机 C 单测强依赖外部 `IDF_PATH` 导致裸环境 CI 失败，且未覆盖 BLE 四配置隔离构建；③ BLE `Ops Ack` `NOTIFY_TX` 竞态、配网期 `net_reset`/`sim_offline` 竞态、`cmd_auth` 未拒重复键与未对时跨重启重放窗口，以及缺乏私有 MQTT Broker 账号密码认证；④ PSRAM 未安全分流、未提取 Flash Coredump 崩溃摘要、RS485 上电继电器失步/`0x06` 异常帧等待、在线遥测缺 `epoch`、`ui_ctrl` 未接 TWDT 与顶栏缺 BLE 即时状态角标，以及全仓架构文档滞后。
- **必要性**：上述缺陷直接关联 `AGENTS.md` 不变量 #1–#6（NOR 1→0 语义、双核与 TWDT、NVS 磨损保护、QoS1 至少一次送达、无 PSRAM 自动回退及分区余量门禁）。

## 2. 现状与根因分析
- **存储与回绕**：`edge_storage.c::invalidate_corrupt_cache_slot` 原硬编码写入 v2 `CACHE_MAGIC_SENT` (`0x5A5AA500`)，导致 v3 模式下 `edge_cache_ack_n` 再次扣减 `s_cache_pending_cnt`；`scan_cache_partition` 与 `edge_syslog.c` 对 `seq_id` 用无符号裸 `>`/`<` 比较且未验证中间扇区尾槽或坏首槽。
- **控制面与鉴权**：`ble_gateway.c` 原单布尔 `s_waiting_ops_ack_tx` 易被前序 ACK 提前唤醒或异常早退死等；`cmd_handler.c` 未拦截配网期 `net_reset`；`prov_worker.c` 试连期 `sim_offline` 干等超时；`cmd_auth.c` 缺入口全树重复键检查，SNTP 未对时仅靠开机秒数 `ts` 与 RAM `nonce` 存在跨重启重放窗口。
- **资源与观测**：`sdkconfig.defaults` 未开启可回退的 Wi-Fi/lwIP 与 mbedTLS PSRAM 分流；`main/CMakeLists.txt` 未引入 `espcoredump`；`telemetry_service.c` 原 `128B` 缓冲容不下 `epoch`（最坏 `136B`）。

## 3. 解决方案与设计依据
- **M1 存储与 CI**：按槽格式写 `CACHE_V3_MAGIC_SENT`/`CACHE_MAGIC_SENT` 并用 `edge_cache_is_magic_sent` 幂等跳过；Pass 1 坏 `VALID` 首槽保留 `sec_seq` 并标 `sec_force_fine`，Pass 2 中间扇区探测尾槽；`edge_cache_v3_codec.c` 实现 `[1, 0xFFFFFFFE]` 模半环比较 `edge_seq_is_newer`/`edge_seq_diff` 覆盖 `cache` 与 `syslog`。内置 `tests/host_c/vendor/cJSON/` 兜底并升级 CI 为 `-D SDKCONFIG` 四配置隔离构建 + `2.5MB` 体积门禁。
- **M2 控制面与私有 MQTT 认证**：`ble_gateway.c` 引入单调 `ack_seq` 覆盖 `NOTIFY_TX`、全早退分支、断连与重置；`cmd_handler.c` 拦截配网期 `net_reset`；`prov_worker.c` 命中 `sim_offline` 先 `net_mqtt_reconfigure_ex(old_cfg)` 再快退。`esp_idf_shim` 补齐 SHA-256/HMAC-SHA256 与 `nvs_get_str` 直编真实 `cmd_auth.c`，入口拒绝全树重复键并在 SNTP 未对时强制绑定持久化 `boot_id`。`"gw_net"` 升级 `v2` (`436B`) 无损兼容 `v1` (`308B`)，守住 `BLE_PROV_MAX_JSON_LEN=512U`，`prov_txn.c` 切换 URI 自动清空旧账密、`app_main.c` 无条件覆盖 Kconfig 默认账密。
- **M3 PSRAM、Coredump、Modbus 与 UI**：启用保持 `CONFIG_SPIRAM_IGNORE_NOTFOUND=y` 无损回退的 `SPIRAM_TRY_ALLOCATE_WIFI_LWIP` 与 `MBEDTLS_DEFAULT_MEM_ALLOC`（禁用 `*_EXTERNAL_MEM_ALLOC`），NimBLE Host 栈升至 `5120B`；接入 `espcoredump` 堆分配提取 `exc_task`/`exc_pc`/`ex_info.exc_cause` 暴露至 `syslog` 与 `get_status`；`modbus_rtu` 区分期望/同步继电器态防 NVS 误覆写并遵循离线退避、`0x06` 3B 头快返、`10ms` 帧间隔；在线 `json_buf` 扩至 `160B` 支持可选 `epoch`；`ui_ctrl` 接 TWDT 且 `mqtt_upload_task` 在 `200ms` 循环即时刷新顶栏 `"ESP32-S3"` + BLE/配网副角标。
- **M4 文档对齐**：同步 `README.md`、`docs/` 三篇架构文档、`ai-workflow/MEMORY.md` 与 `ai-workflow/STATES.md`。

## 4. 前后效果与数据对比
| 维度 / 指标 | 改动前 (Before) | 改动后 (After) | 数据来源 / 验证条件 |
|---|---|---|---|
| 无 `IDF_PATH` 宿主机单测 | 1 项失败（缺 `IDF_PATH`） | **39/39 通过**（含 22 组 C 单测与真实 `cmd_auth.c`） | `python -m unittest discover -s tests -v`（沙箱无 `IDF_PATH` & 激活 IDF 双模式） |
| 四配置隔离固件体积（上限 `2,621,440 B`） | 仅默认/prod 双构建，未隔离 `SDKCONFIG` | `default` `1,555,808 B` / `ble` `1,784,448 B` / `prod` `1,576,960 B` / `prod_ble` `1,839,104 B`（零新增警告） | `idf.py -B build_<cfg> -D SDKCONFIG=... reconfigure build size` |
| Wokwi 稳态与突发压测 | 未验证 `v1.5` PSRAM 分流与 `epoch` | `steady` 20s 缺口 0 / `MaxJitter=0.0ms`；`cmd_burst` 24/24 (100%) / `heap_delta=-28B`；`WiFi/LWIP prefer SPIRAM`；`internal_free_heap=105,583 B` | `wokwi-cli` + `tools/wokwi_stress_bench.py --mode quick` |

## 5. 验证证据与防回归
- **守护测试**：`tests/test_c_host_suite.py`（22 组 C 单测，新增 v3 坏槽/坏首槽/尾槽/模回绕、真实 `cmd_auth.c` 重复键与 `boot_id`、`"gw_net"` v1→v2 兼容与账密合并、Modbus `0x06` 异常快返与退避同步）、`tests/test_cmd_auth.py`、`tests/test_dual_channel_payload.py`、`tests/test_partition_layout.py`、`tests/test_ai_workflow_sync.py`。
- **交付验证**：宿主机单测（`PASS`）、四配置隔离 `idf.py build`（`PASS`）、`wokwi-cli` + `wokwi_stress_bench.py --mode quick`（`PASS`）；ESP32-S3 真机 `default+prod+ble` 私有 Broker 账密回滚与物理按键验证留待真机实测（`MANUAL`）。
- **衍生沉淀**：已同步更新 `ai-workflow/MEMORY.md`（≤100 行）与 `ai-workflow/STATES.md`。
