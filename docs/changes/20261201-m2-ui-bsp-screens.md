# Change Record: `20261201-m2-ui-bsp-screens`

- **Date**: 2026-12-01
- **Spec**: [specs/v1.2/tasks.md](../../specs/v1.2/tasks.md) (`2.1`, `2.2`) / [specs/v1.2/design.md](../../specs/v1.2/design.md) (§2.2)
- **Task Card**: [.ai-tasks/20261201-m2-ui-bsp-screens/task.md](../../.ai-tasks/20261201-m2-ui-bsp-screens/task.md)
- **Type**: Refactor (Track R)

## 1. 背景与目标
`components/gateway_ui/gateway_ui.c`（原 916 行）同时耦合了 SPI/ILI9341/LVGL Port 板级驱动、4 路 GPIO 按键中断与消抖、主监控页/Syslog 分页视图构建与脏检查刷新以及息屏/页面调度状态机。本次完成 `v1.2` M2 的 `2.1` 与 `2.2` 阶段性模块化拆分，保持界面布局、文案、引脚映射与锁顺序零变化。

## 2. 核心变更
- **`components/gateway_ui/priv_include/ui_internal.h`**（新增）：定义 `LCD_*`、`SYSLOG_PAGE_ROWS`、`BTN_*` 常量、`COL_*` 调色板与 `ui_page_t`，声明 `ui_bsp_*`、`ui_screen_main_*`、`ui_screen_syslog_*` 及状态/倒计时协调接口。
- **`components/gateway_ui/ui_bsp.c`**（新增，2.1）：迁出背光 GPIO、`SPI2_HOST` 总线、ILI9341 面板 IO/驱动、DMA 双缓冲降级检查、`esp_lvgl_port` 显示挂载、4 路按键 GPIO 配置、`IRAM_ATTR btn_isr_handler`（仅 `xTaskNotifyFromISR`）与 40ms 软件消抖 `ui_bsp_debounce_accept()`。
- **`components/gateway_ui/ui_screen_main.c`**（新增，2.2）：迁出 `create_metric_card()`、`ui_screen_main_build()` 与 `ui_screen_main_refresh_locked()`，完整保留 `s_main_cache` 脏检查与界面布局（`net_mqtt_get_ip_str()` 留待 2.3 解耦）。
- **`components/gateway_ui/ui_screen_syslog.c`**（新增，2.2）：迁出 `ui_screen_syslog_build()` 与 `ui_screen_syslog_refresh_locked()`，完整保留 6 行倒序展示与 `s_syslog_cache` 脏检查。
- **`components/gateway_ui/gateway_ui.c` & `CMakeLists.txt`**：收敛为 `s_state_mutex` 快照、页面切换状态机、10s 空闲息屏/唤醒与 `ui_ctrl_task` 调度（保持 `lvgl_port_lock -> s_state_mutex` 锁顺序），并将 4 个 `.c` 文件及 `priv_include` 加入构建。

## 3. 不变量与边界检查
- 保持 `diagram.json` 引脚映射（ILI9341 `CS=10, RST=14, DC=9, MOSI=11, SCK=12, LED=8`；按键 `NET=4, PAGE=5, UP=6, DN=7`）与 PSRAM/DMA 双缓冲降级行为。
- 保持 ISR 仅通过 `xTaskNotifyFromISR` 发送轻量 bit 通知，不直接操作 LVGL 或阻塞。
- 保持 `lvgl_port_lock -> s_state_mutex` 锁获取顺序不变。

## 4. 验证证据
- `[TEST]` `python -m unittest discover -s tests -v`：23/23 `OK`（3.758s）。
- `[BUILD]` `idf.py build`（默认配置）：通过（`esp32_s3_edge_gateway.bin` `0x16c020` bytes，43% free），零新增编译警告。
