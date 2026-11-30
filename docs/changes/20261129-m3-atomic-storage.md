# 实现 edge_cache 两阶段掉电原子提交与 syslog v2 序号恢复

- **日期**：2026-11-30
- **类型**：`bugfix`
- **关联任务**：`.ai-tasks/20261129-m3-atomic-storage/task.md`（`specs/v1.1/tasks.md` Task 3.1, 3.2）
- **涉及模块/文件**：`components/edge_storage/include/edge_storage.h`、`components/edge_storage/edge_storage.c`、`tests/host_c/test_host_runner.c`、`tests/test_cache_ring_recovery.py`、`ai-workflow/STATES.md`
- **标签**：`#nor-flash` `#power-loss` `#edge-cache` `#syslog`

## 1. 问题 / 需求背景
- **现象或目标**：原 `edge_cache_push()` 将 `magic` 与载荷一次写入，写中途掉电会留下「`magic=VALID` 但载荷半写」的坏条目；`edge_cache_peek()` 遇损坏槽位仅在 RAM 跳过而不作废，重启后重复计入 `pending_count`；`scan_syslog_partition()` 依赖查找首个 `0xFFFF` 定位写指针，满环回绕且恰好停在扇区边界时全分区无 `0xFFFF`，会误重置 `write_off = 0` 并丢失 `s_log_wrapped`。
- **为何判定为问题 / 必要性**：违背 `AGENTS.md` 不变量 #2（NOR Flash `1 -> 0` 语义与掉电恢复一致性）。

## 2. 排查过程与根因
- **排查链路**：结合 `specs/v1.1/design.md` §2.3 与 `components/edge_storage/edge_storage.c` 逐函数审查，并在宿主机使用 `w64devkit gcc` 编译真实 `edge_storage.c` 进行掉电注入与满环边界验证。
- **根本原因**：
  1. `edge_cache_push()` 把 `CACHE_MAGIC_VALID` 置于偏移 0 且单次写入，无法区分已提交与半写槽位；`scan_cache_partition()` 仅检查前 4 字节 `magic != 0xFFFFFFFF`，未检测「`magic=0xFFFFFFFF` 但载荷非 `0xFF`」的半写脏槽位。
  2. `syslog_entry_t`（`0xA55A`）缺少单调序号，满环无 `0xFFFF` 时冷启动无法判断写指针位置。

## 3. 解决方案与设计依据
- **核心改动思路**：
  1. `edge_cache_push()` 改为两阶段写入：先写除 `magic` 外的 124B 元数据与载荷，再写 4B `CACHE_MAGIC_VALID` 作为原子提交点；新增 `slot_is_all_ff()` 在冷启动扫描与写入前检查整个 128B 槽位，遇非全 `0xFF` 脏槽自动跳至下一扇区擦除。
  2. `scan_cache_partition()` 在扫描期校验有效槽位长度与 CRC32；`edge_cache_peek()` 遇损坏/越界槽位通过 `invalidate_corrupt_cache_slot()` 写入 `CACHE_MAGIC_SENT`（`1 -> 0` 位清零）持久化作废并累加 `edge_cache_corrupt_count()`；`edge_cache_ack()` 写失败时记录 `ESP_LOGE`。
  3. `syslog` 升级为 `SYSLOG_MAGIC_V2`（`0xA55B`）+ 单调 `seq_id` + 截断 `boot_id_lo`（保持 64B 槽位，`msg` 52B），`scan_syslog_partition()` 按全局最大有效 `seq_id` 定位 `s_log_write_off` 与 `s_log_wrapped`，安全忽略旧版 `0xA55A` 条目。
- **备选方案与取舍（Why Not）**：坏条目复用了 `CACHE_MAGIC_SENT`（`0x5A5AA500`）位清零作废并配合 RAM 计数器，未额外引入 `BAD` 魔数，保持扫描状态机简洁。
- **兼容性与不变量核对**：`cache_entry_t`（128B）与 `syslog_entry_t`（64B）保持固定尺寸整除 4KB 扇区；`edge_syslog_record_t` 对外契约不变；已同步 `ai-workflow/STATES.md`、`tests/test_cache_ring_recovery.py` 及修复 `tests/host_c/test_host_runner.c:120` 既有预期公式笔误。

## 4. 前后效果与数据对比
| 维度 / 指标 | 改动前 (Before) | 改动后 (After) | 数据来源 / 验证条件 |
|---|---|---|---|
| 固件体积 (`esp32_s3_edge_gateway.bin`) | `0x163c30` bytes (44% free) | `0x163ff0` bytes (44% free) | `idf.py build` 实测（`edge_storage.c` 零新增警告） |
| 宿主机 C + Python 单测 | 本机缺 gcc 仅 Python 20/21 | **21/21 全绿 (`2.108s`)**，7 组 C 测试全通（零非法 NOR 写） | `HOST_CC="D:\w64devkit\w64devkit\bin\gcc.exe"` + `unittest` |

## 5. 验证证据与防回归
- **守护测试**：`tests/test_c_host_suite.py`（`tests/host_c/test_host_runner.c` 新增 1~127B 全偏移掉电注入与 `syslog` v2 扇区边界恢复用例）、`tests/test_cache_ring_recovery.py`、`tests/test_ai_workflow_sync.py`。
- **交付验证**：`idf.py build`（`PASS`）、`python -m unittest discover -s tests -v`（21/21 `PASS`）。
- **衍生沉淀**：无（未新增通用陷阱文件）。
