# 修复 v1.5 全量审计发现的 P0 离线缓存丢包与 P1/P2 并发、鉴权、UI 及文档缺陷

- **日期**：2026-12-27
- **类型**：`bugfix`
- **关联任务**：`ad-hoc`（v1.5 里程碑全量审计修复，对照 `specs/v1.5/tasks.md`）
- **涉及模块/文件**：`components/edge_storage/edge_storage.c`、`components/modbus_rtu/modbus_rtu.c`、`components/modbus_rtu/include/modbus_rtu.h`、`main/cmd_handler.c`、`main/cmd_auth.c`、`components/gateway_ui/gateway_ui.c`、`components/gateway_ui/priv_include/ui_internal.h`、`main/app_main.c`、`tests/host_c/test_host_runner.c`、`tests/test_cmd_auth.py`、`ai-workflow/STATES.md`、`docs/message-pipeline-architecture.md`、`docs/flash-storage-write-and-delete.md`
- **标签**：`#edge_storage` `#modbus_rtu` `#cmd_auth` `#gateway_ui` `#v1.5` `#bugfix`

## 1. 问题 / 需求背景
- **现象或目标**：对 `v1.5` 进行全量代码审计，核实并修复 8 项有效缺陷（审计清单 #4 CI `export.sh` 与 #10 `STATES.md` `modbus_rtu` 块已在 `30928ca` 修复），涵盖 3 处离线缓存静默丢包（P0）、3 处控制面/总线/UI 缺陷（P1）及 2 处诊断/测试/文档偏差（P2）。
- **为何判定为问题**：P0 缺陷在掉电半写跳扇区、冷启动前坏槽或跨扇区预读遇坏首槽场景下破坏 `s_cache_pending_cnt` 精确性或单 `SENT` 头恢复不变量，导致未确认遥测被静默跳过，直接违反 `AGENTS.md` 不变量 #2 与 #4；P1 缺陷存在跨核 TOCTOU 竞态、C11 浮点强转未定义行为（UB）及 BLE 副角标刷新超时（`500~800ms > 250ms`）。

## 2. 排查过程与根因
- **排查链路**：逐项对照源码与宿主 C 单测，定位出三类核心根因并通过新增宿主回归用例复现。
- **根本原因**：
  1. `edge_storage.c::edge_cache_peek` / `edge_cache_peek_batch` / `edge_cache_ack_n` 对 `magic != VALID`（含半满扇区尾部 `0xFFFFFFFF` 空槽）误调 `decrement_cache_pending_locked()`；冷启动 `fine_scan_cache_sector()` 跳过坏 CRC `VALID` 槽未计数且未作废，运行时再次扣减；`peek_batch()` 在 `collected > 0` 时跨入下一扇区并提前把坏首槽写为 `SENT`，在 `PUBACK` 前掉电会产生两个 `SENT` 头扇区。
  2. `cmd_handler.c` 的 `factory_reset` 调 `modbus_write_single_register()` 而非 `modbus_set_desired_relay_state()`，从站离线时未清 `s_relay_desired`；`modbus_rtu.c::modbus_poll_all()` 锁外读取 `s_relay_desired` 传值存在跨核 TOCTOU；`modbus_rtu.h` 重复定义继电器宏。
  3. `cmd_auth.c::cmd_auth_verify()` 未在 `(uint32_t)`/`(int64_t)` 强转前校验 `isfinite()` 与数值上界；`gateway_ui.c::gateway_ui_update_state()` 未在 BLE/配网/网络状态跃迁时通知 `ui_ctrl_task`；`app_main.c` 将 `ESP_RST_BROWNOUT`/`ESP_RST_PWR_GLITCH` 归入写 Coredump 崩溃日志条件；`tests/test_cmd_auth.py` 缺重复 JSON 键校验用例；`docs/` 含失效链接 `edge_cache.c` 与过期默认值说明。

## 3. 解决方案与设计依据
- **核心改动思路**：
  1. **存储 P0 根治**：`edge_cache_peek`/`peek_batch`/`ack_n` 跳过非 `VALID` 槽绝不扣减 `s_cache_pending_cnt`；`fine_scan_cache_sector()` 对 `pos > 0` 坏 `VALID` 槽当场 `1->0` 标 `SENT`，对 `pos == 0` 坏 `VALID` 槽记入 `s_boot_corrupt_head_bitmap`（擦扇区清位）避免双扣且保单 `SENT` 头；`peek_batch()` 在 `collected > 0 && (off % FLASH_SECTOR_SIZE) == 0` 时直接 `break`，严禁在 `PUBACK` 前改写后续扇区首槽。
  2. **总线与控制面 P1**：`s_relay_desired`/`s_relay_synced` 改 `_Atomic bool`，在 `s_bus_mutex` 内通过 `modbus_write_single_register_locked()` 与 `modbus_sync_desired_relay_if_needed()` 完成重检与写总线；`factory_reset` 改调 `modbus_set_desired_relay_state()`；`cmd_auth.c` 增加 `isfinite()` 与 `[1.0, UINT32_MAX]` / `[0.0, 1e12]` 上界校验；`gateway_ui` 新增 `BTN_BIT_STATE_UPDATE` 在状态跃迁时立即唤醒 `ui_ctrl_task` 刷屏。
  3. **诊断/测试/文档 P2**：`app_main.c` 拆分 `is_crash_reset_reason()` 排除欠压/电源毛刺误报历史 Coredump；`test_cmd_auth.py` 接入 `object_pairs_hook` 重复键拒绝用例；修正 `docs/` 失效路径与批大小默认值并同步 `ai-workflow/STATES.md`。
- **备选方案与取舍（Why Not）**：放弃在 `peek_batch()` 中对所有 `collected > 0` 坏槽一律 `break`，因为同扇区 `pos > 0` 坏槽作废不影响扇区首槽魔数且既有 `v15_1` 契约要求同批跳过；放弃冷启动扫描时直接将 `pos == 0` 坏槽标 `SENT`，避免制造双 `SENT` 头扇区。
- **兼容性与不变量核对**：不改变 Flash `cache`/`syslog` 二进制结构体与分区表布局，完全兼容既有数据与 OTA 回滚；`ai-workflow/STATES.md` 已同步 `edge_cache`、`modbus_rtu`、`gateway_ui` 契约。

## 4. 前后效果与数据对比
| 维度 / 指标 | 改动前 (Before) | 改动后 (After) | 数据来源 / 验证条件 |
|---|---|---|---|
| 半满中间扇区排空（`batch=8`） | 踩入扇区 0 尾部空槽误扣 `pending_cnt`，扇区 1 的 5 条记录静默丢失 | 15 条记录按精确 FIFO 全量排空，`pending_cnt == 0` | `test_host_runner.c::test_v15_audit_p0_cache_drain_and_p1_auth_bounds` (`p0_1`) |
| 冷启动前坏 `VALID` 槽排空 | 运行时作废再次扣减 `pending_cnt`，尾部等量有效记录漏发 | 130 条有效记录全量排空，尾条 `seq=133` 完整保留 | 同上 (`p0_2`) |
| 跨扇区 `peek_batch` 遇坏首槽掉电 | 提前标扇区 1 首槽为 `SENT`，掉电重启丢失扇区 0 尾部 4 条 | 仅返回扇区 0 尾部 4 条不改写扇区 1，掉电重启 8 条全存 | 同上 (`p0_3`) |
| 宿主机单测通过数 | 40 tests OK（22 组 C 测试） | 41 tests OK（23 组 C 测试，新增重复键与 P0/P1 回归） | `python -m unittest discover -s tests -v` |
| 固件构建与体积 | — | `esp32_s3_edge_gateway.bin` = `0x17c0c0` B（OTA 槽剩余 `41%`），零新增告警 | `idf.py build`（ESP-IDF v5.4.4） |

## 5. 验证证据与防回归
- **守护测试**：新增 `tests/host_c/test_host_runner.c::test_v15_audit_p0_cache_drain_and_p1_auth_bounds` 与 `tests/test_cmd_auth.py::TestCmdAuth::test_duplicate_json_keys_rejected_in_strict_and_dev_mode`，既有 `test_ai_workflow_sync.py` 7/7 守护通过。
- **交付验证**：`python -m unittest discover -s tests -v`（`PASS`, 41 tests OK）；`idf.py build`（`PASS`, 退出码 0，零新增告警）；Wokwi/真机 UI 刷新延迟与 RS485 离线 `factory_reset` 联调记为 `MANUAL`。
- **衍生沉淀**：无（未新增独立 `pitfalls/` 文件，`STATES.md` 已同步）。
