# Design & Architecture Notes: esp32-s3-edge-gateway v1.2

> 本文件记录 `v1.2` 里程碑（模块化重构与组件解耦）的问题背景、代码级现状诊断、备选方案取舍（Why Not）与跨模块排雷推演。
> 最终确定的目标态执行清单见 [tasks.md](tasks.md)；规划规范见 [.agents/skills/plan-tasks/SKILL.md](../../.agents/skills/plan-tasks/SKILL.md)。
> 代码规模与依赖引用基于 `v1.1` 冻结基线，实施前须按 `CORE.md` Step 2 重新核对。

## 1. 背景

`v1.1` 完成了宿主机 C 单测与 CI、双核 Modbus 并发与 RS485、Flash 两阶段原子提交与异步 Syslog、缓存 v3 与批量补传、控制面 HMAC/TLS/OTA 自检闭环以及 LVGL 脏刷新与 Coredump 诊断。功能与可靠性加固完成后，全量代码结构审计暴露出三类工程可维护性债务：

1. **单文件膨胀（God File）**：`components/edge_storage/edge_storage.c`（1246+ 行）、`components/gateway_ui/gateway_ui.c`（820+ 行）、`main/app_main.c`（785 行）在多个职责维度上持续叠加，定位与修改局部逻辑时的阅读和回归成本变高。
2. **越界与反向依赖**：底层存储 `edge_storage` 反向依赖 `app_update`（`esp_ota_ops.h`）；表现层 `gateway_ui` 直接穿透调用 `net_mqtt` 与 `edge_storage`；应用入口 `app_main.c` 混杂了启动编排、指令路由、双核遥测任务与 OTA 自检逻辑。
3. **演进护栏要求**：`v1.2` **不新增业务功能、不改变对外协议与持久化二进制格式**，坚持「先物理拆分文件（保外部 API 与行为等价）→ 再接口解耦」的小步策略，每步受宿主机 C/Python 单测与 `idf.py build` 双重门禁保护。

## 2. 现状诊断与拆分边界（按里程碑）

### 2.1 M1 `edge_storage` 内部拆分与 OTA 反向依赖解耦

| 问题 | 现状位置 | 影响 |
|---|---|---|
| 4 个正交子系统混在单文件 | `components/edge_storage/edge_storage.c` 同时包含 NVS 配置（`edge_config_*`）、`boot_id` 与分区初始化、离线缓存（v2/v3 编解码 + 环形队列 + 两阶段冷启动扫描）、异步 Syslog（队列 + Core 0 写入任务 + 倒序读取） | 任何局部改动都需在 1200+ 行上下文中定位，且静态辅助函数与全局状态交织，难以按子域评审与单测 |
| 底层存储反向依赖 OTA | `edge_storage.c` 直接 `#include "esp_ota_ops.h"` 并在 `CMakeLists.txt` 中 `REQUIRES app_update`，仅用于 `is_ota_pending_verify()` 判断是否允许切换 v3 格式 | 存储层感知了 OTA 生命周期，打破分层单向依赖，并迫使宿主机测试桩额外模拟 `esp_ota_ops.h` |

**目标边界**：
- 保持对外统一公共头 `components/edge_storage/include/edge_storage.h` 基本稳定，新增组件私有头 `priv_include/storage_internal.h`（通过 `PRIV_INCLUDE_DIRS` 限制仅组件内部可见）。
- 拆分为 `edge_config.c`、`edge_syslog.c`、`edge_cache_v3_codec.c` 与收敛后的 `edge_storage.c`（初始化 + 环形缓存状态机）。
- 通过 `edge_storage_set_ota_pending_verify(bool pending)` 由 `main/` 在启动与 OTA 自检确认时注入状态，移除 `edge_storage` 对 `app_update` 的依赖。

### 2.2 M2 `gateway_ui` 分层拆分与网络层解耦

| 问题 | 现状位置 | 影响 |
|---|---|---|
| BSP、视图与状态机混写 | `components/gateway_ui/gateway_ui.c` 同时负责 SPI/ILI9341 面板与背光初始化、4 颗按键 GPIO/ISR 与消抖、主监控页与 Syslog 分页渲染、10s 空闲休眠与控制任务 | 修改 UI 布局容易误碰 SPI/DMA/ISR 配置，反之亦然 |
| 表现层穿透调用网络层 | `gateway_ui.c` 直接 `#include "net_mqtt.h"` 并调用 `net_mqtt_get_ip_str()`、`net_mqtt_is_sim_offline()`、`net_mqtt_set_sim_offline()` | UI 组件强耦合网络栈，无法独立测试或复用；`NET` 按键业务动作硬编码在 UI 任务中 |

**目标边界**：
- 内部拆分为 `priv_include/ui_internal.h`、`ui_bsp.c`（SPI/ILI9341/背光/GPIO ISR/防抖）、`ui_screen_main.c`、`ui_screen_syslog.c` 与收敛后的 `gateway_ui.c`（页面状态机与休眠唤醒）。
- 将展示所需的 `ip_str` 纳入 `gateway_ui_state_t` 快照由 `app_main` 填充，将 `NET` 按键触发的模拟断网切换改为通过动作回调注入，彻底从 `gateway_ui/CMakeLists.txt` 移除 `net_mqtt` 依赖。

### 2.3 M3 `main/` 应用编排层瘦身

| 问题 | 现状位置 | 影响 |
|---|---|---|
| 编排入口承担过多业务细节 | `main/app_main.c`（785 行）在已有 `main/cmd_auth.c` 独立的前提下，仍内联了 240+ 行 `handle_single_command()`、3 个双核 FreeRTOS 任务体（`sensor_poll_task` / `mqtt_live_task` / `mqtt_upload_task`）以及 OTA 业务自检逻辑 | 启动流程与业务实现混在一起，文件顶部静态全局状态超过 15 个，跨任务共享状态边界不清晰 |

**目标边界**：
- 拆出 `main/cmd_handler.{h,c}`（与 `cmd_auth.{h,c}` 配对构成控制面）、`main/telemetry_service.{h,c}`（双核采样 + 实时/历史双通道任务）、`main/ota_self_test.{h,c}`（双核心跳与业务连通确认）。
- `main/app_main.c` 收敛为纯初始化顺序编排、上下文装配、回调注入与任务拉起入口。

## 3. 备选方案取舍（Why Not）

1. **为什么不在仓库根目录套一层 `src/` 包含 `main/` 和 `components/`？**
   - ESP-IDF 构建系统（`project.cmake`）默认约定顶层 `main/` 与 `components/` 自动发现机制。强行套一层 `src/` 需要手工覆写 `EXTRA_COMPONENT_DIRS` 等 CMake 配置，还会增加 `idf.py`、Kconfig、IDE 插件与 `tests/test_c_host_suite.py` 的维护摩擦。细分应在组件内部与 `main/` 内部完成，而非破坏框架顶层约定。
2. **为什么本版本暂不将 `edge_syslog` 抽离为独立的 `components/edge_syslog/` 组件？**
   - `edge_syslog` 与 `edge_cache` 目前共享 `s_flash_mutex` 与 `boot_id` 初始化时序，直接拆成两个独立组件会额外引入共享基础组件（如 `edge_sys`）并改动 `net_mqtt`/`edge_ota`/`gateway_ui` 的 `CMakeLists.txt` 与头文件引用，放大单版本爆炸半径。先在 `edge_storage` 内部完成 `edge_syslog.c` 物理隔离，待后续组件数量继续增长时再在 `v1.3` 评估独立成组件。
3. **为什么不合并 M1 的物理拆分与 OTA 解耦为一个任务？**
   - 遵循 `plan-tasks` 单任务手写文件 ≤ 5 的硬约束：先做零 API 变更的物理拆分（每步可机械核对符号与单测），再做公共头文件 API 与 `app_main.c` 调用点变更，任何回归都能精确定位到具体子步骤。

## 4. 跨模块排雷与不变量核对

1. **宿主机 C 单测联动（`tests/test_c_host_suite.py`）**：
   - 拆分 `edge_storage.c` 为多个 `.c` 文件并引入 `priv_include/` 后，必须同步更新 `tests/test_c_host_suite.py` 中的 `sources` 与 `-I` 路径；同时确认各新增 `.c` 文件在 `-std=c11 -Wall -Wextra -Werror` 下零警告通过。
2. **NOR Flash 并发锁域与静态状态可见性**：
   - `edge_storage` 拆分后，原本的 `static` 全局句柄（`s_flash_mutex`、`s_boot_id`、`s_cache_part`、`s_log_part`）改为通过 `storage_internal.h` 的内部函数或 `extern` 共享，严禁扩大对外公开头文件符号面，严禁改变 `s_flash_mutex` 与 NVS 配置锁的加锁顺序。
3. **OTA `PENDING_VERIFY` 注入时序**：
   - 在 `app_main()` 中，必须在调用 `edge_storage_init()` **之前**或紧邻初始化流程明确注入当前 OTA 分区是否处于 `PENDING_VERIFY` 状态（默认为 `true` 保守策略最安全：未显式确认有效前不升级 v3），待 `ota_self_test` 调用 `edge_ota_confirm_valid()` 成功后立即通知 `edge_storage_set_ota_pending_verify(false)`。
4. **双核任务亲和性、栈预算与 TWDT**：
   - M3 拆分 `telemetry_service.c` 与 `ota_self_test.c` 仅迁移代码归属，不得改动 `xTaskCreatePinnedToCore` 的核绑定（Core 1: `sensor_poll` / UI；Core 0: `mqtt_live` / `mqtt_upload` / `edge_ota_task` / `syslog_writer`）、任务优先级、栈大小与 `<= 500ms` 分片喂狗逻辑。
