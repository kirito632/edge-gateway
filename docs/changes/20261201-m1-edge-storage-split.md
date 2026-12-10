# 拆分 edge_storage 单文件为配置、异步日志与 v3 编解码子模块

- **日期**：2026-12-01
- **类型**：`feature`
- **关联任务**：`.ai-tasks/20261201-m1-edge-storage-split/task.md`（`specs/v1.2/tasks.md` `1.1`, `1.2`, `1.3`）
- **涉及模块/文件**：`components/edge_storage/priv_include/storage_internal.h`、`components/edge_storage/edge_config.c`、`components/edge_storage/edge_syslog.c`、`components/edge_storage/edge_cache_v3_codec.c`、`components/edge_storage/edge_storage.c`、`components/edge_storage/CMakeLists.txt`、`tests/test_c_host_suite.py`、`ai-workflow/STATES.md`
- **标签**：`#edge_storage` `#refactor` `#v1.2`

## 1. 问题 / 需求背景
- **现象或目标**：`components/edge_storage/edge_storage.c` 原为 1409 行单文件，同时承载 NVS 配置、异步 Syslog、v3 编解码与环形缓存状态机。按 `v1.2` M1 规划（任务 1.1–1.3）将其拆分为职责单一的子模块，同时保持对外 `edge_storage.h` 签名与二进制布局不变。
- **为何判定为问题 / 必要性**：单文件耦合度高，局部修改需在 1400+ 行上下文中定位，且不利于子域评审与后续解除对 `app_update` 的反向依赖（Task 1.4）。

## 2. 现状与约束分析
- **排查链路**：代码审阅 `edge_storage.c` 及 `git grep -n "edge_storage\.c"`，确认除 `components/edge_storage/CMakeLists.txt` 与 `tests/test_c_host_suite.py` 外无其他文件直接引用 `.c` 源码；`edge_config`、`edge_syslog` 与 `edge_cache` 仅通过 `s_flash_mutex`、`s_log_part`、`s_boot_id` 及编解码辅助函数耦合。
- **核心约束**：必须严格守住 `AGENTS.md` 不变量 #1（Core 0 `syslog_wr` 与 TWDT 分片）、#2（`cache_entry_t` 128B / `cache_entry_v3_t` 32B / `syslog_entry_t` 64B 布局、`1->0` 位清零与 `s_flash_mutex`）与 #3（NVS `"gw_cfg"` 独立 `s_cfg_mutex` 及仅值变 `nvs_commit()`）。

## 3. 解决方案与设计依据
- **核心改动思路**：
  1. 新增组件私有头 `priv_include/storage_internal.h`（通过 `CMakeLists.txt` `PRIV_INCLUDE_DIRS` 暴露给组件内部），统一声明 Flash 结构体、`_Static_assert`、内部共享访问函数与编解码接口。
  2. `edge_config.c` 承载 `edge_config_load()`、`edge_config_save()`、`edge_config_reset()`、`fill_default_config()` 及 `s_cfg_mutex`。
  3. `edge_syslog.c` 承载 `scan_syslog_partition()`、`syslog_write_one_locked()`、`syslog_writer_task()` 及全部 `edge_syslog_*` 接口。
  4. `edge_cache_v3_codec.c` 承载 `edge_storage_slot_is_all_ff()`、`edge_cache_v3_crc()`、`edge_cache_is_magic_valid/sent()`、`edge_cache_is_v2_magic()`、`edge_cache_encode_v3_entry()` 与 `edge_cache_decode_v3_entry()`；`edge_storage.c` 收敛为初始化、`boot_id` 与环形缓存核心。
- **备选方案与取舍（Why Not）**：未将共享状态直接放入公开头 `edge_storage.h`，避免扩大外部可见符号面；也未在本步拆出独立 `edge_syslog` 组件，避免与 `v1.2` M1 范围冲突。
- **兼容性与不变量核对**：`edge_storage.h` 零修改，结构体布局与 NVS/Flash 魔数 100% 不变；`ai-workflow/STATES.md` 已同步 `edge_config` 与 `edge_syslog` 的 Owner 路径。

## 4. 前后效果与数据对比
| 维度 / 指标 | 改动前 (Before) | 改动后 (After) | 数据来源 / 验证条件 |
|---|---|---|---|
| `edge_storage` 源码结构 | 单文件 `edge_storage.c`（1409 行） | 4 个 `.c` + 1 个私有头 `storage_internal.h` | `git diff --stat`（`edge_storage.c` 净减少 600+ 行） |
| 宿主机 C/Python 单测 | 23/23 通过 | 23/23 通过（`-std=c11 -O2 -Wall -Wextra -Werror`） | `python -m unittest discover -s tests -v`（ASCII `TEMP`） |
| 固件构建体积 | `0x16bf20` bytes（43% 空闲） | `0x16bf80` bytes（43% 空闲，`edge_storage` 0 警告） | `idf.py build` |

## 5. 验证证据与防回归
- **守护测试**：`tests/test_c_host_suite.py::TestHostCSuite::test_compile_and_run_c_storage_and_modbus`、`tests/test_ai_workflow_sync.py::TestAiWorkflowSync::test_states_guard_tests_and_owners_exist`
- **交付验证**：`unittest`（23/23 `PASS`）、`idf.py build`（`PASS`，退出码 0）
- **衍生沉淀**：无
