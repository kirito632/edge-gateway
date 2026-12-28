# Design & Architecture Notes: esp32-s3-edge-gateway v1.5

> 本文件记录 `v1.5` 里程碑（存储与控制面缺陷清零、自包含四配置 CI、防跨重启重放与私有 MQTT 认证、Octal PSRAM 无损分流/Coredump 摘要诊断及全仓文档对齐）的问题根因、协议与二进制兼容方案、备选取舍（Why Not）、跨模块排雷及验收矩阵。
> 最终确定的目标态执行清单见 [tasks.md](tasks.md)；规划规范见 [.agents/skills/plan-tasks/SKILL.md](../../.agents/skills/plan-tasks/SKILL.md)。
> 代码现状基于 `v1.4` 收口提交（`HEAD = 37676bc`），实施各子任务前须按 `ai-workflow/CORE.md` Step 2 核对现场。

## 1. 背景与现状缺陷审计

`v1.0`–`v1.4` 已构建起双核 FreeRTOS 调度、NOR Flash 环形缓存 v3、异步 Syslog、双通道 MQTT（QoS0/QoS1）、HMAC-SHA256 下行鉴权、NimBLE LE SC-Only 安全配网/GATT 运维服务及双槽防变砖 OTA 回滚。经全仓源码、测试与 CI 深度审计，当前系统仍存在 **4 类关键缺陷与生产短板**：

| 领域 | 缺陷 / 短板 | 精确源码位置 | 工程后果 |
|---|---|---|---|
| **存储与回绕一致性** | `invalidate_corrupt_cache_slot()` 在 v3 模式下硬编码写入 v2 `CACHE_MAGIC_SENT` (`0x5A5AA500`)，而 `edge_cache_ack_n()` 仅跳过 `CACHE_V3_MAGIC_SENT` (`0x5A5AA5B0`)，对非 `valid_val` 再次扣减 `s_cache_pending_cnt` | `components/edge_storage/edge_storage.c` (`invalidate_corrupt_cache_slot`, `edge_cache_peek_batch`, `edge_cache_ack_n`) | 当批次内夹有 CRC 坏槽时，`pending_cnt` 被**双重扣减**，造成批次尾部记录漏 `SENT`（重复上报）或队列末尾有效数据提前归零漏发 |
| **存储与回绕一致性** | `scan_cache_partition()` 对中间 `VALID` 头扇区直接按满扇区 `4096 / sz` 计入 `pending_count` 且未校验 `VALID` 首槽 CRC；`cache` / `syslog` 对 `seq_id` 采用无符号 `>` / `<` 直接比较 | `edge_storage.c` (`scan_cache_partition`, `fine_scan_cache_sector`)、`edge_syslog.c` (`scan_syslog_partition`, `edge_syslog_read_reverse`) | 曾发生掉电脏槽跳扇区或首槽位翻转时冷启动计数/读指针失准；32 位 `seq_id` 从 `0xFFFFFFFE` 回绕至 `1` 后冷启动指针错位、日志倒序截断 |
| **CI 与宿主机单测** | `test_c_host_suite.py` 强依赖外部环境变量 `IDF_PATH` 读取 `$IDF_PATH/components/json/cJSON/cJSON.c`，而 `.github/workflows/ci.yml` 的 `host-tests` 运行在裸 `ubuntu-latest` 无 IDF 环境；`firmware-build` 未覆盖 BLE 叠加层且未隔离 `-D SDKCONFIG` | `tests/test_c_host_suite.py`、`.github/workflows/ci.yml` | GitHub Actions `host-tests` 必败并阻断后续固件构建；本地沙箱/无 IDF 主机无法按 `README.md` 运行单测；BLE 与 `prod+ble` 配置缺乏 CI 编译守护 |
| **控制面竞态与安全** | ① `ble_gateway` 所有 `Ops Ack` 共用单一 `s_waiting_ops_ack_tx` + `s_notify_tx_sem`；② BLE `net_reset` 入队即返 `ok:true`，配网活跃时被 `prov_worker` 静默丢弃；③ 试连中途开 `sim_offline` 干等 45s；④ `cmd_auth` 未拒重复键，且 SNTP 未同步时仅靠开机秒数 `ts` + RAM `nonce` 防重放；⑤ 不支持 MQTT `username`/`password` | `ble_gateway.c`、`cmd_handler.c`、`prov_worker.c`、`cmd_auth.c`、`edge_config.c`、`net_mqtt.c` | ① 前序 `get_status` 的 `NOTIFY_TX` 可能提前唤醒 BLE `reboot` 导致重启回执丢失；② 出现假成功回执；④ 隔离内网无 NTP 时存在**跨重启指令重放窗口**；⑤ 无法接入要求账号密码的私有工业 Broker |
| **资源、诊断与硬件边界** | ① 启用 8MB Octal PSRAM 但 Wi-Fi/lwIP 与 mbedTLS 仍挤占内部 SRAM，且 NimBLE Host 栈仅 `4096B`；② `coredump` 仅检查分区存在，未提取崩溃摘要；③ RS485 上电继电器写失败即永久失步、`0x06` 异常帧需苦等 `300ms`、帧间固定死等 `50ms`、遥测缺绝对 UTC 时间戳；④ `ui_ctrl_task` 未接 TWDT 且主屏无 BLE 窗口即时指示；⑤ 多篇 `docs/` 与 `README.md` 架构图滞后在 `v1.0`–`v1.2` | `sdkconfig.defaults*`、`app_main.c`、`modbus_rtu.c`、`telemetry_service.c`、`gateway_ui/`、`docs/*.md`、`README.md` | TLS + BLE 共存时内部 SRAM 与 NimBLE Host 栈余量偏紧；现场 Panic/WDT 复位后无法远程获知崩溃点；上电初期外设未就绪导致继电器状态撕裂；文档与代码事实脱节 |

---

## 2. 目标架构与核心机制设计

### 2.1 存储一致性修复、坏首槽保留细扫、尾槽探测与 32 位序号模回绕（P0，关联不变量 #2）

#### 2.1.1 v3 坏槽作废魔数对齐与幂等跳过

1. **按版本写入对应 `SENT` 魔数**：将 `invalidate_corrupt_cache_slot(uint32_t slot_off, bool v3_mode)` 参数化——v3 路径写入 `CACHE_V3_MAGIC_SENT` (`0x5A5AA5B0`)，v2 路径写入 `CACHE_MAGIC_SENT` (`0x5A5AA500`)，两者均严格遵守 NOR Flash `1 -> 0` 位清零铁律（`0xB6 -> 0xB0`、`0xA6 -> 0x00`）。
2. **`edge_cache_ack_n()` 兼容双版本 `SENT` 跳过**：在 `edge_cache_ack_n()` 中将已删除槽判定从 `magic == sent_val` 收紧为 `edge_cache_is_magic_sent(magic)`（同时识别 `0x5A5AA5B0` 与历史遗留的 `0x5A5AA500`），仅推进 `s_cache_read_off` 而**绝不重复扣减 `s_cache_pending_cnt`**，保证 `peek_batch -> publish_qos1_sync -> ack_n` 在夹杂任意数量损坏槽位时 `pending_cnt` 与 `acked` 精确守恒。

#### 2.1.2 坏首槽不丢扇区细扫与中间扇区尾槽探测（保持极速冷启动下的精确恢复）

- **Pass 1 首槽 CRC 校验与防丢扇区铁律**：
  - **严禁对 `SENT` 首槽因坏 CRC 跳过扇区**：若 slot 0 曾因 CRC 损坏被运行时作废为 `SENT`，其槽体仍保留原坏 CRC，但同扇区 `slot 1..127` 完全可能是未发送的有效 `VALID` 记录；因此 `SENT` 首槽只要 `magic` 与 `seq_id` 合法即正常记入 `sec_seq[s]` 参与 `sent_cand_sec` 竞选。
  - **仅对 `VALID` 首槽验 CRC，失败时保留扇区并标记强制细扫**：对于 v3 `VALID` 首槽（恰好 32B 零额外 I/O；v2 首槽按需补读 96B），若 `magic` 与 `seq_id` 合法但 CRC 校验失败，**绝不能令 `sec_seq[s] = 0` 跳过该扇区**（否则会丢失同扇区后续 127 条有效记录，甚至令 `tail_sec` 倒退回上一扇区）；正确做法是照常记录 `sec_seq[s]` / `sec_magic[s]` 并标记 `sec_force_fine[s] = true`。
- **Pass 2 中间扇区尾槽探测与 `read_off` 精确恢复**：
  - 对除 `tail_sec` 与 `sent_cand_sec` 外的中间 `VALID` 头扇区：若 `sec_force_fine[s] == false`，额外读取该扇区**最后一个槽位**（v3 32B / v2 128B）：仅当首末槽均为 CRC 有效的 `VALID` 且模回绕序号差恰等于 `(FLASH_SECTOR_SIZE / sz) - 1` 时，按 `FLASH_SECTOR_SIZE / sz` O(1) 计入 `pending_count`；
  - 若 `sec_force_fine[s] == true`、末槽为 `0xFFFFFFFF`（曾因半写脏槽提前跳扇区）或末槽 CRC/序号差不匹配，则对该扇区执行 `fine_scan_cache_sector()` 精确统计 `valid_cnt` 与 `min_valid_off`；
  - 若 `min_valid_sec` 触发了细扫：当 `valid_cnt > 0` 时 `read_off` 取细扫得出的首个有效槽偏移 `min_valid_off`（而非盲取 `min_valid_sec * 4096`），当整扇区 `valid_cnt == 0` 时顺延至下一含有效记录的扇区。

#### 2.1.3 32 位单调 `seq_id` 模回绕安全比较（带非法值下溢防护）

- `cache` 与 `syslog` 的合法 `seq_id` 定义域为 `[1, 0xFFFFFFFE]`（共 $N = 2^{32} - 2$ 个值，跳过 `0` 与 `0xFFFFFFFF`）。
- 在 `edge_cache_v3_codec.c` / `storage_internal.h` 中定义纯函数 `edge_seq_is_newer(uint32_t a, uint32_t b)`：
  - **前置下溢保护**：若 `a == 0U || a == 0xFFFFFFFFU || b == 0U || b == 0xFFFFFFFFU || a == b`，立即返回 `false`，杜绝 `0 - 1` 无符号下溢；
  - 将合法序号映射至 `[0, N-1]`（`ua = a - 1U`, `ub = b - 1U`），计算模 $N$ 前向距离 `dist = (ua >= ub) ? (ua - ub) : (N - (ub - ua))`；当 `0U < dist && dist < (N / 2U)` 时判定 `a` 比 `b` 更新（同理提供 `edge_seq_diff(newer, older)` 供尾槽跨回绕差值核验）。
  - 由于 1MB 分区最多容纳 `32,768` 条缓存或 `16,384` 条日志（远小于 $N / 2 \approx 2.14 \times 10^9$），模半环比较在任意回绕边界（如 `0xFFFFFFFD, 0xFFFFFFFE, 1, 2`）均严格全序无歧义。
  - 统一替换 `fine_scan_cache_sector()`、`scan_cache_partition()`、`scan_syslog_partition()` 与 `edge_syslog_read_reverse()` 中的裸 `>` / `<` 比较。

---

### 2.2 自包含宿主机 C 单测与四配置隔离 CI 矩阵（P0）

1. **内置 MIT 兜底 `cJSON`**：
   - 将与 ESP-IDF v5.4 同版本的上游 `cJSON.{c,h}` 放入 `tests/host_c/vendor/cJSON/`（仅用于宿主机单测编译，不参与 ESP-IDF 固件构建，避免与 IDF 内置 `json` 组件符号冲突）。
   - `tests/test_c_host_suite.py` 解析策略改为：若设置了 `IDF_PATH` 且 `$IDF_PATH/components/json/cJSON/cJSON.c` 存在且当前进程可读（`os.access(..., os.R_OK)` 并实际尝试打开），则优先使用 IDF 源码；否则无缝回退至 `tests/host_c/vendor/cJSON/`。由此保证在裸 `ubuntu-latest`、Windows 受限沙箱与未装 ESP-IDF 的开发机上 `python -m unittest discover -s tests -v` 均可 100% 离线自包含通过。
2. **GitHub Actions 四配置隔离构建与体积审计**：
   - 在 `.github/workflows/ci.yml` 的 `firmware-build` Job 中覆盖全部 4 套配置，且**每套非默认构建均显式传入 `-B <dir> -D SDKCONFIG=<dir>/sdkconfig`**（防止 `idf.py` 默认读写根目录 `./sdkconfig` 造成跨配置串染）：
     1. `default`（`-B build_default -D SDKCONFIG=build_default/sdkconfig`，`SDKCONFIG_DEFAULTS="sdkconfig.defaults"`）
     2. `ble`（`-B build_ble -D SDKCONFIG=build_ble/sdkconfig`，`SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.ble"`）
     3. `prod`（`-B build_prod -D SDKCONFIG=build_prod/sdkconfig`，`SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.prod"`）
     4. `prod_ble`（`-B build_prod_ble -D SDKCONFIG=build_prod_ble/sdkconfig`，`SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.prod;sdkconfig.defaults.ble"`）
   - 每次构建输出 `idf.py size` 并校验生成的 `.bin` 小于 `ota_0` 分区上限 `0x280000`（`2.5 MB`）。

---

### 2.3 控制面竞态消除、未对时 `boot_id` 防重放与 C 单测直编（P0，关联不变量 #1, #4）

#### 2.3.1 BLE `Ops Ack` `NOTIFY_TX` 全路径序号精确匹配

- 在 `ble_gateway.c` 中引入单调递增 32 位 `s_ops_ack_seq`、目标等待序号 `s_latest_ops_ack_target_seq` 与已完成序号 `s_completed_ops_ack_seq`：
  - **入队成功才提交目标序号**：`ble_gateway_send_ops_ack()` 先分配 `seq = ++s_ops_ack_seq` 写入 `item.ack_seq`，仅当 `xQueueSend(s_ctrl_tx_queue, &item, 0) == pdTRUE` 时才更新 `s_latest_ops_ack_target_seq = seq`；若入队失败则不推进目标序号并直接返回 `ESP_ERR_NO_MEM`；
  - **全早退分支无死等推进**：`ble_tx_task` 消费 `BLE_CTRL_TX_OPS_ACK` 时，无论因连接断开/`conn_gen` 失配/CCCD 未订阅跳过，还是 `send_notify_mtu_safe()` 内部命中任一早退分支（`eff == 0`、低 MTU 降级 `snprintf` 失败、`ble_hs_mbuf_from_flat` OOM、`ble_gatts_notify_custom() != 0`），均立即推进 `s_completed_ops_ack_seq = item.ack_seq` 并 `xSemaphoreGive(s_notify_tx_sem)`；仅当 `ble_gatts_notify_custom() == 0` 成功交由协议栈发送时记录 `s_inflight_ops_ack_seq = item.ack_seq`，在 `BLE_GAP_EVENT_NOTIFY_TX` 回调中推进 `s_completed_ops_ack_seq` 并释放信号量；
  - **断连/协议栈重置兜底清空**：在 `BLE_GAP_EVENT_DISCONNECT` 与 `ble_on_reset()` 中，直接将 `s_completed_ops_ack_seq` 推进至 `s_latest_ops_ack_target_seq` 并释放 `s_notify_tx_sem`（防止尚在 `s_ctrl_tx_queue` 未取出的项卡住等待者）；
  - `ble_gateway_wait_notify_tx(timeout_ms)` 循环等待直至 `(int32_t)(s_completed_ops_ack_seq - target_seq) >= 0` 或 `!ble_gateway_is_connected()` 或超时，彻底消除前序 `get_status` 的 `NOTIFY_TX` 提前唤醒 `reboot` 以及异常早退死等的竞态。

#### 2.3.2 配网期 `net_reset` 互斥与 `sim_offline` 先回滚 RAM 配置再快退

- **配网期拦截 `net_reset`**：`cmd_handler.c` 在执行 BLE `net_reset` 前检查 `s_ctx.is_prov_active && s_ctx.is_prov_active()`——若配网非 `IDLE`，立即拒绝并返回 `{"ok":false,"err":"prov_in_progress"}`，杜绝入队假成功。
- **`sim_offline` 强制回滚旧配置再快退（严防恢复联网后直连未验证新 Broker）**：
  - 进入 `TRIAL_CONNECTING` 时 `net_mqtt` 的 RAM 配置已被切换为未验证的 `target_cfg`。若试连轮询中途检测到 `net_mqtt_is_sim_offline() == true`，**绝不能直接退出并打开上行闸门**（否则用户再次按 `NET` 恢复联网时会带着打开的上行闸门连向未验证 Broker 导致缓存外泄）；
  - 正确流程：`TRIAL_CONNECTING` 检测到 `sim_offline` 时，将 `s_txn.fail_err = PROV_ERR_SIM_OFFLINE`、`s_txn.state = PROV_STATE_ROLLBACK`，照常进入 `run_recovery_loop()` 调用一次 `net_mqtt_reconfigure_ex(old_cfg, ...)` **把 `net_mqtt` RAM 与 Wi-Fi STA 配置还原为 `old_cfg`**（`net_mqtt_reconfigure` 在 `s_sim_offline == true` 时不会发起物理连接）；随后在 `RECOVERING` 循环首拍检测到 `net_mqtt_is_sim_offline() == true` 时立即以 `recovered = false` 结束恢复等待、打开上行闸门并推送 `FAILED(SIM_OFFLINE, rec=false)` Notify，既保证配置安全回滚又消除 45 秒干等。

#### 2.3.3 `cmd_auth` 入口全树重复键拒绝、未对时 `boot_id` 防重放与宿主机直编

1. **宿主机直编基础设施先行**：
   - 在 `tests/test_c_host_suite.py` 的 `SHIM_FORWARD_HEADERS` 中补齐 `"mbedtls/md.h"`；
   - 在 `tests/host_c/esp_idf_shim.{h,c}` 中补齐 `nvs_get_str()` 桩以及基于标准 FIPS 180-4 SHA-256 + RFC 2104 HMAC-SHA256 的 `mbedtls_md_info_from_type()` / `mbedtls_md_hmac()` 桩，将真实 `main/cmd_auth.c` 纳入宿主机 C 编译套件。
2. **入口递归全树重复 JSON 键拒绝**：
   - 在 `cmd_auth_verify()` **最入口**（早于 `DEV_BYPASS` 判断与 `"sig"` 提取）对整个 `root` 递归检查同层重复键：一旦命中任意重复键（包括双 `"sig"`、双 `"cmd"` 或开发模式无签名包中的重复键），立即设 `*err_out = "invalid_json"` 并返回 `false`（不经过 `build_canonical_json()` 的 `auth_invalid_sig` 错误映射）。
3. **SNTP 未对时下的 `boot_id` 绑定防跨重启重放**：
   - `cmd_auth.c` 显式引入 `"edge_storage.h"` 读取 `edge_storage_get_boot_id()`；
   - **当 `time_synced == true` 时**：保持既有契约 100% 向后兼容（UTC Epoch `ts` 时间窗 + 16 槽 `nonce`；若指令额外携带可选整数 `"boot"` 字段则须等于当前 `boot_id`，否则返回 `"auth_boot_mismatch"`）；
   - **当 `time_synced == false` 且需验签时**：强制要求签名 JSON 携带正整数 `"boot"` 且等于当前持久化 `edge_storage_get_boot_id()`（缺失或不等返回 `"auth_boot_mismatch"`）；`"boot"` 作为普通顶层字段自动进入排序规范化 JSON 参与 HMAC-SHA256 计算，使旧开机周期抓获的未对时签名包在设备重启后**永久失效**（`DEV_BYPASS` 无 `sig` 调试包不受影响）；同步更新 `tests/test_cmd_auth.py` 参考模型与未对时用例。

---

### 2.4 `"gw_net"` 原子 Blob `v2`（兼容 `v1`）与私有 MQTT Broker 账号密码鉴权（P1，关联不变量 #3）

#### 2.4.1 二进制兼容布局（零隐式填充 + `v1` 无损升级）

保留内部 `v1`（`308B`）只读兼容结构体用于冷启动迁移，将现役 `gateway_net_config_t` 升级至 `GW_NET_CFG_VERSION = 2U`（`436B`）：

```c
#define GW_NET_CFG_MAGIC      0x47574E43U /* "GWNC" */
#define GW_NET_CFG_VERSION_V1 1U
#define GW_NET_CFG_VERSION    2U

typedef struct {
    char uri[128];
    char client_id[64];
    char username[65]; /* 0..64B printable UTF-8/ASCII + '\0' */
    char password[65]; /* 0..64B printable UTF-8/ASCII + '\0' */
} gateway_mqtt_cfg_t;

typedef struct {
    uint32_t           magic;         /* offset 0,   4B: 0x47574E43 "GWNC" */
    uint16_t           version;       /* offset 4,   2B: current = 2 */
    uint16_t           reserved;      /* offset 6,   2B */
    char               wifi_ssid[33]; /* offset 8,  33B */
    char               wifi_pass[65]; /* offset 41, 65B */
    gateway_mqtt_cfg_t mqtt;          /* offset 106, 322B (128+64+65+65) */
    uint8_t            has_wifi;      /* offset 428, 1B */
    uint8_t            has_mqtt;      /* offset 429, 1B */
    uint8_t            pad[2];        /* offset 430, 2B explicit padding */
    uint32_t           crc32;         /* offset 432, 4B: covers bytes 0..431 */
} gateway_net_config_t;

_Static_assert(offsetof(gateway_net_config_t, crc32) == 432, "net_cfg v2 layout");
_Static_assert(sizeof(gateway_net_config_t) == 436, "net_cfg v2 size");
```

- **向后兼容加载（`edge_net_config_load`）**：
  - 先用 `nvs_get_blob(h, "net_cfg", NULL, &blob_len)` 探测长度：
  - 若 `blob_len == 436`：按 `v2` 读取并校验 `magic == 0x47574E43`、`version == 2`、各字符串末尾 `\0` 与 `crc32`；
  - 若 `blob_len == 308`：按内部静态 `gateway_net_config_v1_t`（`_Static_assert(sizeof == 308)`）读取并校验 `version == 1` 与 `crc32`，校验通过后映射至 `out_cfg`（`mqtt.username` / `mqtt.password` 置空串 `""`，不主动写 NVS 以免无变更磨损 Flash）；
  - 其余长度或校验失败一律返回 `ESP_ERR_NOT_FOUND` 并清零输出，无缝回退编译默认配置。
- **保存与磨损保护（`edge_net_config_save`）**：始终构造清零后的 `v2` Blob（`436B`），仅在磁盘尚无同内容 `v2` Blob 时才执行 `nvs_set_blob()` + `nvs_commit()`。

#### 2.4.2 严守 BLE GATT `512B` 属性上限、快照安全合并与全链路脱敏

- **严守蓝牙核心规范 ATT `512B` 属性上限（`BLE_PROV_MAX_JSON_LEN = 512U` 不突破）**：
  - 蓝牙核心规范规定单个 GATT 属性最大长度为 **`512` 字节**（`BLE_ATT_ATTR_MAX_LEN = 512`；未开启 GATT Blob Transfer 时 NimBLE `ble_att_svr_prep_validate()` 及 iOS/Android BLE 栈均会在回调前直接拒绝 `> 512B` 的 Prepare/Execute Write）。因此 **`BLE_PROV_MAX_JSON_LEN` 严格维持 `512U`**；
  - 常规组合配网 JSON（SSID + 密码 + URI + 账密通常 `180~360B`）可单次提交；对于所有字段同时取极限最大长度的极端场景，既有两阶段协议天然支持分步增量提交（先发 `{"wifi":{...}}` 再发 `{"mqtt":{...}}`，单包上限仅 `~380B`）；
  - `mqtt` 对象新增可选键 `"username"`（`0..64B`，禁控制字符）与 `"password"`（`0..64B`，禁控制字符），在 `ble_prov_req_t` 中同步记录 `has_mqtt_username` / `has_mqtt_password` 布尔标志，区分“未传该键”与“显式传空串 `""` 清空凭据”。
- **快照合并与 `app_main` 无条件覆盖语义**：
  - 在 `prov_txn` 的 `merge_target_config()` 中：若 `has_mqtt_username`/`has_mqtt_password` 为真则采用新值（含 `""` 清空）；若未传对应键且 `mqtt_uri` 未变则继承旧快照凭据；若切换了新 `mqtt_uri` 而未传账密则自动清空旧账密，防止旧 Broker 密码跨站外泄；
  - **关键加载边界**：在 `app_main.c` 加载有效 `"gw_net"` 配置时，只要 `net_cfg.has_mqtt && net_cfg.mqtt.uri[0] != '\0'`，**必须无条件采用 `net_cfg.mqtt.username` 与 `net_cfg.mqtt.password`（包括空串 `""`）** 覆盖 Kconfig 默认值（不同于 `client_id` 的非空才覆盖），防止用户通过 BLE 切到匿名 Broker 后重启回退泄漏 Kconfig 默认账密！
- **Kconfig、`net_mqtt` 与脱敏红线**：
  - `Kconfig.projbuild` 新增 `CONFIG_GATEWAY_MQTT_USERNAME` 与 `CONFIG_GATEWAY_MQTT_PASSWORD`（默认均为空串 `""`）；
  - `net_mqtt` 新增 `net_mqtt_start_ex()` / `net_mqtt_reconfigure_ex()`（保留原接口作为空凭据转发包装），非空时填入 `mqtt_cfg.credentials.username` 与 `mqtt_cfg.credentials.authentication.password`；
  - `mqtt.password` 与 `wifi_pass` 严禁出现在任何 `ESP_LOG*`、`edge_syslog`、`get_status`、`Ops Result` 或 BLE `READ`/`NOTIFY` 中，临时缓冲用毕立即 `memset(0)`。

---

### 2.5 Octal PSRAM 无损分流、NimBLE 栈加固、Coredump 摘要与硬件/UI 可观测性（P1，关联不变量 #1, #5, #6）

#### 2.5.1 PSRAM 分流排雷与 NimBLE Host 栈加固（守住 `CONFIG_SPIRAM_IGNORE_NOTFOUND=y`）

1. **PSRAM 无损回退分流**：
   - 经核查工作区 `sdkconfig`（ESP-IDF v5.4）：`CONFIG_SPIRAM_USE_MALLOC=y` 默认已开，但 `CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP` 未开且 `CONFIG_MBEDTLS_INTERNAL_MEM_ALLOC=y`。
   - **严禁启用** `CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC=y` 或 `CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_EXTERNAL=y`（底层直调 `MALLOC_CAP_SPIRAM`，无 PSRAM 时返回 `NULL` 违反不变量 #6）。
   - **安全组合**：在 `sdkconfig.defaults` 启用 `CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP=y`、`CONFIG_MBEDTLS_DEFAULT_MEM_ALLOC=y` 并设 `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=4096`（保持 `CONFIG_SPIRAM_IGNORE_NOTFOUND=y` 与 `RESERVE_INTERNAL=32768`）；在 `sdkconfig.defaults.ble` 显式保持 `CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_DEFAULT=y`。
2. **NimBLE Host 任务栈余量加固**：
   - 当前 `build_ble/sdkconfig` 中 `CONFIG_BT_NIMBLE_HOST_TASK_STACK_SIZE=4096`，在 GATT Write 回调内需承载 `buf[513]`、`ble_prov_req_t`、`prov_event_t` 及 `cJSON` 解析栈帧。在 `sdkconfig.defaults.ble` 中显式设置 `CONFIG_BT_NIMBLE_HOST_TASK_STACK_SIZE=5120`，预留安全栈余量。

#### 2.5.2 Flash Coredump 崩溃摘要提取与远程诊断

- **组件依赖与堆分配防护**：
  - `main/CMakeLists.txt` 显式列出了 `REQUIRES`，必须将 `espcoredump` 加入 `REQUIRES` 方可合法引用 `#include "esp_core_dump.h"`；
  - `esp_core_dump_summary_t` 体积较大，在 `app_main.c` 启动阶段须通过 `calloc(1, sizeof(esp_core_dump_summary_t))` 在堆上临时分配、提取完毕立即 `free()`，避免压迫 `main` 任务栈；
  - 受 `#if CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH && CONFIG_ESP_COREDUMP_DATA_FORMAT_ELF` 保护，调用 `esp_core_dump_image_check()` 与 `esp_core_dump_get_summary()` 提取崩溃任务名 `summary->exc_task`、程序计数器 `summary->exc_pc` 与 Xtensa 异常原因码 **`summary->ex_info.exc_cause`** 缓存至轻量静态摘要结构；
  - 若本次复位原因为异常复位（`panic`/`task_wdt`/`int_wdt`/`wdt`/`cpu_lockup`）且存在有效 Coredump，自动写入一条 `GW_LOG_ERROR` `edge_syslog`；在 `cmd_handler.c` 的 `get_status` 中向后兼容暴露 `coredump_valid`（布尔）及（有效时）`last_crash: {"task":"...","pc":"0x...","cause":N}`。

#### 2.5.3 Modbus RS485 遵循退避的上电继电器同步、异常帧快返与 `160B` 遥测可选 `epoch`

1. **常量去重、防 NVS 误覆写与遵循离线退避的上电同步**：
   - 在 `modbus_rtu.h` 统一定义 `MODBUS_RELAY_SLAVE_ADDR` (`0x01`) 与 `MODBUS_RELAY_REG_ADDR` (`0x0010`)；
   - `modbus_rtu` 区分**期望继电器态** `s_relay_desired`（`modbus_get_relay_state()` 返回该值，确保上电待同步期间执行 `set_interval` 调用 `persist_current_config()` 不会把未同步的 `false` 写回 NVS 抹掉原有 `relay=1` 配置）与**硬件已同步标记** `s_relay_synced`：
     - `app_main` 上电加载 NVS `cfg.relay_state` 后设置期望态并尝试首次硬件写入；若失败则置 `s_relay_synced = false`；
     - 在 `modbus_poll_all()` 中，仅当 `!s_relay_synced` 且**从站 `0x01` 不处于离线退避跳过周期（`s_dev_backoff[0].skip_remaining == 0U`）** 时才执行一次补偿 `0x06` 写入（失败则计入从站 `0x01` 退避，绝不每周期死磕 `300ms` 击穿 `v1.3` 退避保护）；`cmd_handler` 显式执行 `set_relay` 时仍同步返回真实总线写结果，仅在成功时更新期望态与 NVS。
2. **`0x06` 写单个寄存器异常帧 3B 头快返 & `10ms` 帧间静默**：将 `modbus_write_single_register()` 硬件读取改为两段式（先读 3B 头识别 `0x86` 异常帧补读 2B CRC 快返，正常回显补读 5B）；将 `modbus_poll_all()` 在线从站末尾延时从 `50ms` 收敛至 `10ms`。
3. **扩容 `json_buf[160]` 支持遥测可选 `epoch` 字段**：
   - 既有单条遥测 JSON 最坏长度已达 `116B`，追加 `,"epoch":1798000000`（`+19B`）后达 `135B`（含 `\0` `136B`），若维持 `telemetry_service.c` 原有的 `char json_buf[128]` 会触发 `(size_t)len >= sizeof(json_buf)` 静默丢包！
   - 因此将 `mqtt_live_task` 与 `mqtt_upload_task` 的在线单条缓冲 `json_buf` 扩容至 **`160B`**；仅在实时流（`mqtt_live`）或在线无积压直发历史流且 `net_mqtt_is_time_synced() == true` 时追加 `"epoch":<utc_sec>`；**离线写入 Flash 缓存（含 `edge_storage.c` v2 128B 槽与 v3 `cached_buf` / `s_batch_buf` 补传）不追加 `epoch`**，确保 100% 兼容既有 `128B` v2 槽上限与 `2048B` 16 条批量补传缓冲。

#### 2.5.4 `gateway_ui` 看门狗守护、`200ms` 状态跃迁即时推送与顶栏双角标布局

1. **`ui_ctrl_task` 接入 TWDT**：在 `gateway_ui.c` 的 `ui_ctrl_task`（Core 1，100ms 节拍）入口注册 `esp_task_wdt_add(NULL)` 并每轮喂狗，使 UI 控制死锁纳入 20s TWDT 与 `PENDING_VERIFY` 回滚保护。
2. **消除慢采样下的 UI 状态反馈延迟**：`telemetry_service.c` 的 `mqtt_upload_task` 在 `200ms` 外层循环中持续追踪 `(ble_window, ble_connected, prov_active)` 快照——一旦任一状态发生跃迁（如长按 `PAGE` 3s 打开 `PHYSICAL` 窗口），即使当前采样周期长达 `60s` 无新传感器样本，也**立即调用 `push_ui_snapshot()`**，确保 `< 250ms` 内刷新屏幕（绝不会等到 `10s` 自动息屏后才更新）。
3. **240px 顶栏无遮挡双角标布局与统一文案**：
   - 将 `ui_screen_main.c` 顶栏左侧标题由 `"ESP32-S3 GATEWAY"` 精简为 `"ESP32-S3"`（`x=8..80`），释放顶栏右侧 `152px` 空间并排容纳**蓝牙/配网副角标**与原有的**网络主角标**（`SIM OFF` / `MQTT ON` / `MQTT...` / `WIFI...` 始终保留可见、不被遮挡）；
   - 统一全仓副角标文案：配网事务活跃显示 `PROV...`（青色），物理窗口开启显示 `BLE PHY`（琥珀色），远程窗口开启显示 `BLE REM`（青色），窗口已关但 BLE 仍保持连接显示 `BLE ON`（绿色），其余空闲/关闭态自动隐藏副角标。

---

## 3. 备选方案取舍（Why Not）

1. **为什么未对时防重放采用“`boot_id` 签名绑定”，而不是“每次收到指令把 `nonce` 写入 NVS”？**
   - 若每条 MQTT 下行指令都向 NVS 持久化 `nonce`，高频查询或重放包洪泛会造成严重的 NVS Flash 擦写放大，违反 `AGENTS.md` 不变量 #3。`boot_id` 仅在每次冷启动写一次 NVS `"gw_sys"`，在 `time_synced == false` 时强制签名绑定 `boot_id`，以**零运行时 Flash 写入**彻底阻断跨重启重放。
2. **为什么维持 `BLE_PROV_MAX_JSON_LEN = 512U` 而不开启 NimBLE Blob Transfer 扩到 `640B`？**
   - 蓝牙核心规范 ATT 属性值硬上限为 `512B`，iOS/Android 原生 BLE API 与常见调试工具（如 nRF Connect）对标准 GATT Write 均受 `512B` 约束；既有 `prov_txn` 已原生支持分步增量合并配网（先写 Wi-Fi 再写 MQTT），维持 `<= 512B` 兼容性最佳且节省栈空间。
3. **为什么宿主机单测内置 `tests/host_c/vendor/cJSON/` 兜底，而不是把 CI `host-tests` 塞进 `espressif/idf` 容器？**
   - 数 GB 的 IDF 容器拉取慢，且无法解决本地未激活 ESP-IDF 或受限沙箱运行 `python -m unittest discover -s tests -v` 失败的问题。“优先可读 `$IDF_PATH` 源码、否则自动回退内置 MIT `cJSON`”同时兼顾了一致性与零依赖离线自包含速度。
4. **为什么 `v1.5` 不把 Modbus 改造成动态 NVS 自定义寄存器点表？**
   - 动态点表会打破 `cache_entry_v3_t` 32B 定长位域打包格式与遥测 JSON 契约，爆炸半径过大；`v1.5` 聚焦收敛 RS485 同步/异常帧/退避边界，动态多从站点表留待后续版本专项设计。

---

## 4. 里程碑划分与验收矩阵

| 里程碑 | 核心产出 | 关键验收判据 |
|---|---|---|
| **`M1` (`v1.5.0`)** | `edge_storage` v3 坏槽魔数修复 + 坏首槽保留细扫/尾槽探测 + 32 位 `seq_id` 模回绕；内置兜底 `cJSON` + GitHub Actions 四配置隔离 CI | 无 `IDF_PATH` 环境下 `unittest` 全绿；夹杂坏槽 `peek_batch + ack_n` 的 `pending_cnt` 零漂移；坏首槽不丢同扇区后续有效记录；`seq_id` 跨 `0xFFFFFFFE -> 1` 回绕扫描精确；`-D SDKCONFIG` 隔离四配置构建体积均 `< 2.5MB` |
| **`M2` (`v1.5.1`)** | BLE `NOTIFY_TX` 全路径序号匹配、`net_reset` 互斥、`sim_offline` 先回滚旧配置再快退；`cmd_auth` 全树重复键拒绝 + 未对时 `boot_id` 防重放 + C 直编单测；`"gw_net"` v2（`<=512B` GATT）MQTT 账号密码认证 | 高频 `get_status` 后紧跟 BLE `reboot` 不提前截断回执且早退不死等；试连期按 `NET OFF` 后再恢复联网仍连旧网不泄密；双 `"sig"` 重复键返回 `invalid_json`；未对时旧 `boot_id` 签名包返回 `auth_boot_mismatch`；`v1` 308B Blob 无损升级；切匿名 Broker 不回退泄漏 Kconfig 默认账密 |
| **`M3` (`v1.5.2`)** | Octal PSRAM 安全分流 + NimBLE Host 5KB 栈；`espcoredump` 堆分配崩溃摘要上报；Modbus 遵循退避的上电继电器同步/`0x06` 快返/`10ms` 间隔；`160B` 在线缓冲可选 `epoch`；`ui_ctrl` TWDT + `200ms` 即时双角标指示 | 开启 PSRAM 分流后内部堆余量提升且关 PSRAM 正常启动；异常复位后 `get_status` 暴露 `last_crash`（`ex_info.exc_cause`）；`60s` 慢采样下长按 `PAGE` 3s 仍在 `< 250ms` 内显示 `BLE PHY` 且不遮挡 `MQTT ON` / `SIM OFF` |
| **`M4` (`v1.5.3`)** | `README.md`、`docs/` 三篇架构文档与 `MEMORY.md` 全面对齐 `v1.5` 代码现状 + 全量收口回归 | 所有文档中的队列深度、锁名、任务拓扑、四命名空间 NVS 表与源码 100% 一致；`test_ai_workflow_sync.py` 与四配置编译/仿真/真机回归全绿 |
