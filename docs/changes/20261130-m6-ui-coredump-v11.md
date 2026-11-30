# M6：LVGL 脏检查按需重绘、GPIO 按键中断消抖、Flash Coredump 与 v1.1 收口

- **日期**：2026-11-30
- **类型**：`perf` / `feature`
- **关联任务**：`.ai-tasks/20261130-m6-ui-coredump-v11/task.md`（`specs/v1.1/tasks.md` `6.1`、`6.2`、`6.3`）
- **涉及模块/文件**：`components/gateway_ui/gateway_ui.c`、`components/gateway_ui/include/gateway_ui.h`、`components/edge_storage/edge_storage.c`、`components/edge_storage/include/edge_storage.h`、`main/app_main.c`、`main/Kconfig.projbuild`、`partitions.csv`、`sdkconfig.defaults`、`ai-workflow/STATES.md`、`tests/test_partition_layout.py`
- **标签**：`#lvgl` `#gpio-isr` `#coredump` `#diagnostics` `#v1.1`

## 1. 问题 / 需求背景
- **现象或目标**：`gateway_ui` 原实现每 `500ms` 无条件重设全部主屏/日志屏 LVGL 控件并依赖 `50ms` 轮询扫描 4 颗按键（无消抖）；系统缺少 Flash `coredump` 分区与运行时复位原因/任务栈高水位/最小剩余堆观测指标，现场异常难以事后定位。
- **为何判定为问题 / 必要性**：无条件控件刷新造成无谓 SPI 重绘；纯轮询无消抖在真实按键硬件上易误触；缺少 coredump 与栈/堆水位无法量化校准双核任务栈配额。

## 2. 现状与约束分析
- **排查链路**：代码审查 `components/gateway_ui/gateway_ui.c::refresh_main_screen_locked`、`refresh_syslog_screen_locked`、`ui_ctrl_task` 与 `partitions.csv` 8MB 布局（`syslog` 止于 `0x720000`，尾部剩余 `896KB`）。
- **核心约束**：
  - 严禁改动 `ota_0`/`ota_1`/`cache`/`syslog` 既有偏移与大小（`AGENTS.md` 不变量 #2、#5、#6），且经 OTA 升级的旧分区表设备可能无 `coredump` 分区，必须仅告警不崩溃。
  - 4 颗按键引脚（`NET=4, PAGE=5, UP=6, DN=7`）须与 `diagram.json` 保持一致；无 PSRAM 时双缓冲分配必须安全降级。

## 3. 解决方案与设计依据
- **核心改动思路**：
  1. **LVGL 脏检查按需刷新**：在 `gateway_ui.c` 新增 `main_render_cache_t` 与 `syslog_render_cache_t`，仅当网络徽章、传感器数值/进度条、缓存计数/颜色、IP/休眠倒计时或日志行内容实际变化时才调用 `lv_label_set_text` / `lv_bar_set_value`。
  2. **GPIO 边沿中断 + 软件消抖**：`init_input_gpios()` 将 4 颗按键配为 `GPIO_INTR_NEGEDGE`，`IRAM_ATTR` `btn_isr_handler()` 仅通过 `xTaskNotifyFromISR` 投递位掩码；`ui_ctrl_task()` 改为 `xTaskNotifyWait(100ms)` 事件驱动并实施 `40ms` 软件消抖。
  3. **Kconfig 显示参数与 DMA 降级**：在 `main/Kconfig.projbuild` 新增 `CONFIG_GATEWAY_LCD_PIXEL_CLOCK_MHZ`（默认 `20`）与 `CONFIG_GATEWAY_LCD_DOUBLE_BUFFER`（默认 `n`）；启用双缓冲前检查 `heap_caps_get_largest_free_block(MALLOC_CAP_DMA)`，不足则告警回退单缓冲。
  4. **Flash `coredump` 与运行时诊断**：在 `partitions.csv` 尾部 `0x720000` 追加 `64KB` `coredump` 分区并开启 `CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH=y`（ELF + CRC32）；`app_main.c` 启动时记录 `esp_reset_reason()` 至 `syslog` 并探测 `coredump` 分区，`get_status` 向后兼容新增 `reset_reason`、`min_free_heap`、`coredump_part` 与各常驻任务 `stack_hwm` 字节数。
- **备选方案与取舍（Why Not）**：未复用 `syslog` 分区存 coredump，避免破坏不变量 #2 的环形日志布局；未在 ISR 内执行延时消抖，避免阻塞中断上下文。
- **兼容性与不变量核对**：完全满足 `AGENTS.md` 不变量 #1~#6；`ai-workflow/STATES.md` 已同批新增 `gateway_ui` 登记块并更新 `app_main`。

## 4. 前后效果与数据对比
| 维度 / 指标 | 改动前 (Before) | 改动后 (After) | 数据来源 / 验证条件 |
|---|---|---|---|
| UI 500ms 刷新行为 | 全屏控件无条件调用 `lv_label_set_text`/`lv_bar_set_value` | 仅脏字段触发 LVGL 控件更新 | `components/gateway_ui/gateway_ui.c` 代码审查 + Wokwi 仿真 |
| 物理按键采集 | `50ms` 轮询，无软件消抖 | `GPIO_INTR_NEGEDGE`（`Intr:2`）+ `xTaskNotifyFromISR` + `40ms` 消抖 | Wokwi 启动串口日志 `GPIO[4..7] Intr:2` |
| 崩溃与健康可观测性 | 无 `coredump` 分区；`get_status` 仅含 `free_heap` | `coredump @ 0x720000 (64KB)` + 复位原因入 `syslog` + `min_free_heap`/`stack_hwm` | Wokwi 日志 `Found partition 'coredump' @ 720000 65536 bytes` |
| 默认配置固件体积 | `0x166ea0` B（剩余 `44%`，M5 基线） | `0x16bf20` B（剩余 `43%`） | `idf.py build` 输出（含 Flash coredump ELF） |
| 生产安全叠加镜像体积 | `0x171000` B（剩余 `42%`，M5 基线） | `0x171000` B（剩余 `42%`，已签名） | `SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.prod"` 构建输出 |

## 5. 验证证据与防回归
- **守护测试**：新增 `tests/test_partition_layout.py`（分区偏移锁定、非重叠、8MB 上界与默认配置校验）；全量宿主机单测 `python -m unittest discover -s tests -v` **23/23 PASS**（含 `test_ai_workflow_sync.py` 6/6 与 `test_c_host_suite.py`）。
- **交付验证**：默认配置 `idf.py build`（`PASS`，零新增警告）；生产叠加配置 `build_prod`（`PASS`，零新增警告，临时私钥已清理 `KEY_EXISTS=False`）；Wokwi CLI 20s 仿真冒烟（`PASS`，`coredump` 就绪、`Reset reason: poweron`、`10s` 息屏、双通道 MQTT 稳定、零 TWDT 复位）；Wokwi 四键交互与 MQTTX `get_status` 字段核对标为 `MANUAL`。
- **衍生沉淀**：无新增 `pitfalls/`；`specs/v1.1/tasks.md` 全部里程碑（M1~M6）已勾选完成。
