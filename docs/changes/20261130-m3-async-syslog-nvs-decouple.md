# 异步 Syslog 落盘队列与 NVS 锁解耦 (v1.1 Task 3.3 & 3.4)

- **日期**：2026-11-30
- **类型**：`perf`
- **关联任务**：`.ai-tasks/20261130-m3-async-syslog-nvs-decouple/task.md`（`specs/v1.1/tasks.md` `3.3`, `3.4`）
- **涉及模块/文件**：`components/edge_storage/edge_storage.c`、`components/edge_storage/include/edge_storage.h`、`components/edge_storage/CMakeLists.txt`、`components/edge_ota/edge_ota.c`、`main/app_main.c`、`tests/host_c/*`、`tests/test_c_host_suite.py`、`ai-workflow/STATES.md`
- **标签**：`#syslog` `#freertos` `#nvs` `#twdt` `#m3`

## 1. 问题 / 需求背景
- **现象或目标**：将 `syslog` NOR Flash 写入改为非阻塞异步队列与 Core 0 低优先级后台落盘，新增 `edge_syslog_flush(timeout_ms)` 保护重启/回滚尾日志，并将 `edge_config_*` NVS 读写从 `s_flash_mutex` 解耦。
- **为何判定为问题 / 必要性**：`edge_syslog_write()` 原先在 Wi-Fi/MQTT 事件回调、LVGL UI 与传感器轮询上下文中直接持 `s_flash_mutex` 同步擦写 Flash（跨扇区擦除期间会暂停双核 Cache）；同时 `edge_config_*` 复用 `s_flash_mutex` 造成 NVS 与 `cache`/`syslog` 不必要的锁争用。

## 2. 现状与约束分析
- **排查链路**：检索全库 `edge_syslog`、`edge_config`、`esp_restart` 与 `rollback` 调用点，确认 `edge_ota_rollback_and_reboot()`、`ota_worker_task()` 成功重启与 `app_main.c` 远程 `reboot` 为受控重启路径；同时确认宿主机单测需通过 `esp_idf_shim` 编译原样 `edge_storage.c`。
- **核心瓶颈**：
  1. `components/edge_storage/edge_storage.c::edge_syslog_write` 同步持锁写 Flash，高并发日志或跨扇区擦除会拖慢实时回调与双核响应；
  2. `edge_config_load`/`save`/`reset` 共用 `s_flash_mutex`；
  3. 异步化后若重启前不等待排空队列，最后几条关键状态日志会丢失。

## 3. 解决方案与设计依据
- **核心改动思路**：
  1. `edge_storage.c` 新增有界队列 `s_log_queue`（深度 `32`）与 `syslog_queue_item_t`（在 `edge_syslog_write()` 调用时刻捕获 `timestamp_ms`），队满非阻塞返回 `ESP_ERR_NO_MEM` 并累加 `edge_syslog_drop_count()`；
  2. Core 0 创建低优先级任务 `syslog_wr`（`prio=2`, `stack=3072`），接入 TWDT（`<=500ms` 唤醒喂狗），每批最多写 `8` 条后释放 `s_flash_mutex`；
  3. 新增 `edge_syslog_flush(timeout_ms)`（宿主机无后台任务 `s_log_task == NULL` 时直接排空队列），并在 `edge_ota_rollback_and_reboot()`、`ota_worker_task()` 重启前及 `app_main.c` 远程 `reboot` 前调用；
  4. 新增独立 `s_cfg_mutex` 保护 `edge_config_load`/`save`/`reset`，与 `s_flash_mutex` 解耦。
- **设计依据**：遵循 `AGENTS.md` 不变量 #1（分片休眠喂狗、Core 0 归属）与 #3（存储分层与值变化才 `nvs_commit`）。
- **备选方案与取舍（Why Not）**：放弃「RAM 环形缓冲 + 定时刷写」，因其崩溃丢失窗口更大且仍需 `flush` 语义（见 `specs/v1.1/design.md §3`）。
- **兼容性与不变量核对**：`syslog_entry_t`（64B `SYSLOG_MAGIC_V2`）与 `cache_entry_t` 二进制格式不变；`ai-workflow/STATES.md` 已同步更新。

## 4. 前后效果与数据对比
| 维度 / 指标 | 改动前 (Before) | 改动后 (After) | 数据来源 / 验证条件 |
|---|---|---|---|
| `edge_syslog_write()` 阻塞性 | 持 `s_flash_mutex` 同步擦写 Flash | 非阻塞入有界队列（深度 32），队满丢弃并计数 | `edge_storage.c` + `test_async_syslog_queue_drop_and_flush` |
| NVS 配置锁竞争 | 与 `cache`/`syslog` 共用 `s_flash_mutex` | 独立 `s_cfg_mutex` 保护，值未变不触发 `nvs_commit` | `edge_storage.c` + `test_nvs_wear_protection_and_factory_reset` |
| 固件体积 (`esp32_s3_edge_gateway.bin`) | `0x163ff0` bytes（44% free） | `0x164290` bytes（44% free） | `idf.py build`（`+0x2a0` / +672B，零新增警告） |

## 5. 验证证据与防回归
- **守护测试**：`tests/host_c/test_host_runner.c::test_async_syslog_queue_drop_and_flush`（新增）、`test_syslog_v2_sector_boundary_wrap_and_reverse_read`（更新为在读取前调用 `edge_syslog_flush(1000)`）
- **交付验证**：
  - `python -m unittest discover -s tests -v`（`HOST_CC=D:\w64devkit\w64devkit\bin\gcc.exe`）：`PASS`（`Ran 21 tests in 2.271s`, `OK`，含 8 组 C 单测）
  - `idf.py build`：`PASS`（exit 0，`0x164290` bytes，零新增警告）
  - Wokwi CLI 仿真：`wokwi-cli --timeout 20000 .` 跑通启动、联网、`boot_id=1` `seq=1..16`（1000ms 节拍）、QoS0/QoS1 PUBACK 及 10s 息屏，无 TWDT 复位；交互按键断网/翻页/重启恢复为 `MANUAL`
- **衍生沉淀**：无
