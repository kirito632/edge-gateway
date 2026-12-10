# Implementation Plan: esp32-s3-edge-gateway v1.2 (Modular Refactoring & Decoupling)

> **Status**: `Completed (Frozen)`
> **Design & Architecture Notes**: [design.md](design.md)
> **Predecessor**: [../v1.1/tasks.md](../v1.1/tasks.md)

## Goals & Traceability Index

- **G1 (`edge_storage` Sub-module Decomposition & OTA Decoupling)**: 将单文件 1200+ 行的 `edge_storage.c` 拆分为配置、异步日志、v3 编解码与环形缓存核心等职责单一的源码单元，并消除底层存储对 `app_update` / `esp_ota_ops.h` 的反向依赖；保持 `edge_storage.h` 向后兼容、Flash 二进制布局与 `s_flash_mutex` 并发语义零破坏（关联 `AGENTS.md` 不变量 #2, #3, #5）。
- **G2 (`gateway_ui` Layered Separation & Network Decoupling)**: 将 `gateway_ui` 拆分为板级外设/按键驱动（BSP）、页面视图与状态机三层，并通过状态快照与回调注入彻底移除 `gateway_ui` 对 `net_mqtt` 的直接依赖，保持既有 ILI9341 显示、脏刷新优化与四键交互语义不变（关联不变量 #1, #6）。
- **G3 (`main/` Orchestration Slimming)**: 将 `app_main.c` 中的下行指令路由、双核遥测/补传任务与 OTA 业务自检抽离为独立领域模块，使 `app_main.c` 收敛为纯启动初始化与依赖装配入口，保持双核亲和性、任务栈配额与 TWDT 分片喂狗语义不变（关联不变量 #1, #4, #5）。

---

## Tasks

- [x] 1. `edge_storage` 内部模块化拆分与 OTA 反向依赖解耦 (`M1`: `G1`)
  - [x] 1.1 抽取 `edge_storage` 内部公共头与 NVS 配置子模块 (`edge_config`) ([design.md §2.1](design.md))
    - Meta: `Track: R | Redlines: #5, #6 | Verify: full | Depends on: none`
    - Files: `components/edge_storage/priv_include/storage_internal.h`, `components/edge_storage/edge_config.c`, `components/edge_storage/edge_storage.c`, `components/edge_storage/CMakeLists.txt`, `tests/test_c_host_suite.py`
    - Spec:
      - 新增组件私有头 `priv_include/storage_internal.h`（通过 `CMakeLists.txt` 的 `PRIV_INCLUDE_DIRS "priv_include"` 暴露给组件内部），承载跨 `.c` 共享的内部句柄、锁访问接口与通用辅助声明，对外 `include/edge_storage.h` 签名零变动。
      - 将 `edge_config_load()` / `edge_config_save()` / `edge_config_reset()` 及默认配置填充迁移至 `edge_config.c`，完整保留 NVS `"gw_cfg"` 命名空间、独立配置锁及“仅值变更才 `nvs_commit()`”磨损保护语义（守住不变量 #3）。
      - 同步更新 `components/edge_storage/CMakeLists.txt` 的 `SRCS` / `PRIV_INCLUDE_DIRS` 与 `tests/test_c_host_suite.py` 的宿主机编译源码和头文件路径列表。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `idf.py build` 零新增警告

  - [x] 1.2 抽取异步系统日志子模块 (`edge_syslog`) ([design.md §2.1](design.md))
    - Meta: `Track: R | Redlines: #5, #6 | Verify: full | Depends on: 1.1`
    - Files: `components/edge_storage/edge_syslog.c`, `components/edge_storage/priv_include/storage_internal.h`, `components/edge_storage/edge_storage.c`, `components/edge_storage/CMakeLists.txt`, `tests/test_c_host_suite.py`
    - Spec:
      - 将 `syslog` 分区冷启动扫描（`scan_syslog_partition`）、后台 Core 0 写入任务（`syslog_writer_task`）、异步队列、`edge_syslog_write/writef/flush/count/drop_count/read_reverse/get_task_stack_hwm_bytes` 迁移至 `edge_syslog.c`。
      - 通过 `storage_internal.h` 共享 `s_flash_mutex` 与 `boot_id` 读取入口，严守既有锁顺序、非阻塞队列丢弃策略与 4KB 扇区边界恢复不变量（守住不变量 #1, #2）。
      - 同步更新 `components/edge_storage/CMakeLists.txt` 与 `tests/test_c_host_suite.py`。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `idf.py build` 零新增警告

  - [x] 1.3 抽取 `edge_cache` v3 二进制编解码与校验纯逻辑模块 (`edge_cache_v3_codec`) ([design.md §2.1](design.md))
    - Meta: `Track: R | Redlines: #5 | Verify: full | Depends on: 1.2`
    - Files: `components/edge_storage/edge_cache_v3_codec.c`, `components/edge_storage/priv_include/storage_internal.h`, `components/edge_storage/edge_storage.c`, `components/edge_storage/CMakeLists.txt`, `tests/test_c_host_suite.py`
    - Spec:
      - 将 v2/v3 魔数判定、CRC32 计算、`encode_v3_entry()`、`decode_v3_entry()`、`slot_is_all_ff()` 等无状态编解码/校验函数迁移至 `edge_cache_v3_codec.c`，使 `edge_storage.c` 收敛为初始化与环形缓存状态机核心。
      - 不修改任何结构体内存布局、魔数常量或 CRC 计算范围，确保与既有 Flash 持久化数据 100% 二进制兼容（守住不变量 #2）。
      - 同步更新 `components/edge_storage/CMakeLists.txt` 与 `tests/test_c_host_suite.py`。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `idf.py build` 零新增警告

  - [x] 1.4 解除 `edge_storage` 对 `app_update` 的反向依赖（OTA 待验证态由调用方注入） ([design.md §2.1, §3, §4](design.md))
    - Meta: `Track: R | Redlines: #5, #6 | Verify: full | Depends on: 1.3`
    - Files: `components/edge_storage/include/edge_storage.h`, `components/edge_storage/edge_storage.c`, `components/edge_storage/CMakeLists.txt`, `main/app_main.c`, `tests/host_c/test_host_runner.c` (sync: `ai-workflow/STATES.md`)
    - Spec:
      - 从 `edge_storage.c` 移除 `#include "esp_ota_ops.h"` 与 `is_ota_pending_verify()`，并从 `components/edge_storage/CMakeLists.txt` 的 `REQUIRES` 中移除 `app_update`。
      - 在 `edge_storage.h` 提供显式状态注入接口（例如 `edge_storage_set_ota_pending_verify(bool pending)`，由 `app_main` 在初始化及 OTA 自检确认时同步更新），保持“OTA `PENDING_VERIFY` 期间禁止切换至 v3 格式”的防回滚兼容语义不变（守住不变量 #2, #5）。
      - 更新宿主机 C 单测用例覆盖注入态（`pending=true` 维持 v2 兼容，`pending=false` 且 v2 排空后切至 v3）。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `idf.py build` 零新增警告

  - [x] 1.5 Checkpoint — M1 存储层模块化拆分与掉电一致性回归收口
    - Meta: `Track: N | Redlines: none | Verify: full | Depends on: 1.1, 1.2, 1.3, 1.4`
    - Files: none
    - Spec:
      - 验证 `components/edge_storage/` 各子文件职责清晰、无反向/循环组件依赖，宿主机全量 C/Python 掉电注入单测与默认/生产双配置固件构建均通过。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + 默认配置与 `sdkconfig.defaults.prod` `idf.py build` 均零新增警告

- [x] 2. `gateway_ui` 板级驱动、页面视图与网络层解耦 (`M2`: `G2`)
  - [x] 2.1 拆分 ILI9341/SPI 板级驱动与 GPIO 按键中断层 (`ui_bsp`) ([design.md §2.2](design.md))
    - Meta: `Track: R | Redlines: #5, #6 | Verify: full | Depends on: 1.5`
    - Files: `components/gateway_ui/priv_include/ui_internal.h`, `components/gateway_ui/ui_bsp.c`, `components/gateway_ui/gateway_ui.c`, `components/gateway_ui/CMakeLists.txt`
    - Spec:
      - 新增组件私有头 `priv_include/ui_internal.h`，将 SPI 总线初始化、ILI9341 面板挂载、背光控制、4 颗按键 GPIO 配置、`IRAM_ATTR` 中断服务程序与软件消抖逻辑迁移至 `ui_bsp.c`。
      - 严格保持 `diagram.json` 引脚映射（ILI9341 `CS=10, RST=14, DC=9, MOSI=11, SCK=12, LED=8`；按键 `NET=4, PAGE=5, UP=6, DN=7`）、PSRAM 优雅降级及 ISR 仅发轻量通知的不变量（守住不变量 #1, #6）。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `idf.py build` 零新增警告

  - [x] 2.2 拆分主监控页与 Syslog 分页视图 (`ui_screen_main`, `ui_screen_syslog`) ([design.md §2.2](design.md))
    - Meta: `Track: R | Redlines: #5 | Verify: full | Depends on: 2.1`
    - Files: `components/gateway_ui/ui_screen_main.c`, `components/gateway_ui/ui_screen_syslog.c`, `components/gateway_ui/priv_include/ui_internal.h`, `components/gateway_ui/gateway_ui.c`, `components/gateway_ui/CMakeLists.txt`
    - Spec:
      - 将主监控屏构建/脏检查刷新拆至 `ui_screen_main.c`，将 Syslog 分页屏构建/倒序刷新拆至 `ui_screen_syslog.c`；`gateway_ui.c` 收敛为页面切换状态机、10s 空闲息屏唤醒与 `ui_ctrl_task` 调度。
      - 完整保留既有 LVGL 脏检查按需重绘行为与锁获取顺序，不改变任何界面元素布局与文案。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `idf.py build` 零新增警告

  - [x] 2.3 引入 UI 状态快照扩展与动作回调，移除 `gateway_ui` 对 `net_mqtt` 的直接依赖 ([design.md §2.2, §3](design.md))
    - Meta: `Track: R | Redlines: #5, #6 | Verify: full | Depends on: 2.2`
    - Files: `components/gateway_ui/include/gateway_ui.h`, `components/gateway_ui/gateway_ui.c`, `components/gateway_ui/ui_screen_main.c`, `components/gateway_ui/CMakeLists.txt`, `main/app_main.c` (sync: `ai-workflow/STATES.md`)
    - Spec:
      - 在 `gateway_ui_state_t` 中纳入展示所需的只读网络摘要字段（如 `ip_str`），由 `app_main` 填充快照，消除 `ui_screen_main.c` 对 `net_mqtt_get_ip_str()` 的直接调用。
      - 提供轻量交互回调注册（如 `on_toggle_sim_offline`），由 `app_main` 注入 `net_mqtt` 模拟断网切换实现；从 `components/gateway_ui/CMakeLists.txt` 的 `REQUIRES` 中移除 `net_mqtt` 与冗余未用依赖。
      - 保持 `NET` 按键防抖与模拟断网切换行为与重构前完全一致。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `idf.py build` 零新增警告
    - Hardware/Sim Gate: 在 2.4 Checkpoint 验证 Wokwi ILI9341 主页 IP 展示、四键切换与 `NET` 断网模拟交互回归

  - [x] 2.4 Checkpoint — M2 UI 分层与 Wokwi 交互回归收口
    - Meta: `Track: N | Redlines: none | Verify: full | Depends on: 2.1, 2.2, 2.3`
    - Files: none
    - Spec:
      - 核对 `gateway_ui` 组件依赖图已不再耦合 `net_mqtt`，执行全量单测、固件编译与 Wokwi 仿真界面回归。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `idf.py build` 零新增警告
    - Hardware/Sim Gate: Wokwi 仿真核对主界面数据/IP 刷新、`[N]` 断网键、`[P]`/`[U]`/`[D]` 日志翻页与 10s 自动息屏唤醒均正常

- [x] 3. `main/` 应用编排层瘦身与按领域拆分 (`M3`: `G3`)
  - [x] 3.1 拆出下行指令路由与回执模块 (`cmd_handler`) ([design.md §2.3](design.md))
    - Meta: `Track: R | Redlines: #5, #6 | Verify: full | Depends on: 2.4`
    - Files: `main/cmd_handler.h`, `main/cmd_handler.c`, `main/app_main.c`, `main/CMakeLists.txt` (sync: `ai-workflow/STATES.md`)
    - Spec:
      - 将下行命令队列消费（`on_mqtt_cmd` / `process_pending_commands`）、`handle_single_command()` 指令路由与 `publish_cmd_ack()` 抽离至 `main/cmd_handler.c`，与既有 `main/cmd_auth.c` 形成清晰的控制面配对。
      - 通过显式上下文结构或访问接口读写运行时配置（`poll_interval_ms`、`relay`）及诊断状态，严守既有 MQTT JSON 契约、鉴权逻辑、错误码与回执字段零变化（守住不变量 #4）。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `idf.py build` 零新增警告

  - [x] 3.2 拆出双核遥测采集、实时直发与离线补传服务 (`telemetry_service`) ([design.md §2.3, §4](design.md))
    - Meta: `Track: R | Redlines: #5, #6 | Verify: full | Depends on: 3.1`
    - Files: `main/telemetry_service.h`, `main/telemetry_service.c`, `main/app_main.c`, `main/CMakeLists.txt`
    - Spec:
      - 将 `sensor_poll_task`（Core 1）、`mqtt_live_task`（Core 0）、`mqtt_upload_task`（Core 0）及 UI 快照推送逻辑迁移至 `main/telemetry_service.c`。
      - 严格保持双核亲和性、任务优先级与栈大小、绝对采样周期抗漂移、`<= 500ms` 分片喂狗、QoS1 PUBACK 后才 `edge_cache_ack()`/`edge_cache_ack_n()` 等全部运行时不变量（守住不变量 #1, #4）。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `idf.py build` 零新增警告

  - [x] 3.3 拆出双核 OTA 业务自检模块 (`ota_self_test`) 并收敛 `app_main.c` ([design.md §2.3, §4](design.md))
    - Meta: `Track: R | Redlines: #5, #6 | Verify: full | Depends on: 3.2`
    - Files: `main/ota_self_test.h`, `main/ota_self_test.c`, `main/app_main.c`, `main/CMakeLists.txt`
    - Spec:
      - 将 `check_ota_self_test()`、双核心跳健康检查与 `on_ota_done()` 回调迁移至 `main/ota_self_test.c`，在自检通过确认有效时同步通知 `edge_storage` 解除 `PENDING_VERIFY` 写入保护。
      - `main/app_main.c` 收敛为纯系统启动编排、组件初始化顺序控制、回调注入与任务拉起入口，保持复位原因记录与 `coredump` 分区探测逻辑完整。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `idf.py build` 零新增警告
    - Hardware/Sim Gate: 在 3.4 Checkpoint 验证双核任务运行、`get_status` 栈水位与 MQTTX 指令/补传全链路回归

  - [x] 3.4 Checkpoint — M3 应用层瘦身与 v1.2 架构重构全量回归收口
    - Meta: `Track: N | Redlines: none | Verify: full | Depends on: 3.1, 3.2, 3.3`
    - Files: none
    - Spec:
      - 执行宿主机全量单测、默认与生产双配置固件构建、组件依赖图复核（无循环/反向依赖）与各模块代码规模/任务栈水位复核，完成 Wokwi + MQTTX 端到端功能等价回归，冻结 `v1.2` 里程碑。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + 默认配置与 `sdkconfig.defaults.prod` `idf.py build` 均零新增警告
    - Hardware/Sim Gate: Wokwi + MQTTX 端到端回归（双通道遥测、断网批量补传、`set_relay`/`set_interval`/`get_status` 指令回执、LVGL 四键与息屏交互）无行为退化
