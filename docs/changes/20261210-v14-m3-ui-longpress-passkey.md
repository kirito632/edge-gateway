# 改造 `gateway_ui` 支持 PAGE 键释放短按 / 长按 3s 维护窗口与 Passkey 覆盖层 (v1.4 M3 3.3)

- **日期**：2026-12-10
- **类型**：`feature`
- **关联任务**：`.ai-tasks/20261210-v14-m3-ui-longpress-passkey/task.md`（`specs/v1.4/tasks.md` `3.3`）
- **涉及模块/文件**：`components/gateway_ui/{include/gateway_ui.h,priv_include/ui_internal.h,ui_bsp.c,gateway_ui.c,ui_screen_main.c}`、`ai-workflow/STATES.md`
- **标签**：`#ui` `#lvgl` `#gpio` `#ble-passkey`

## 1. 问题 / 需求背景
- **现象或目标**：在 BLE 广播超时关闭且 Wi-Fi 失联时，现场工程师需要无需重刷固件的物理恢复入口（长按 PAGE 键 3s 拉起 `PHYSICAL` 维护窗口），并在 LE SC-Only 配对时在 ILI9341 屏幕显示一次性 6 位动态 Passkey。
- **为何判定为问题 / 必要性**：既有按键驱动全量使用 `GPIO_INTR_NEGEDGE`（按下瞬间即翻页），无法区分短按翻页与长按 3s 维护；同时跨核调用 LVGL 显示 Passkey 若不规范锁顺序会破坏 `lvgl_port_lock -> s_state_mutex` 不变量（关联 `AGENTS.md` 不变量 #1、#6）。

## 2. 现状与约束分析
- **触摸复用排雷**：检索发现 `ui_screen_main.c` 与 `ui_screen_syslog.c` 的触摸翻页按钮均发送 `BTN_BIT_PAGE`。若物理 PAGE 键电平状态机直接复用 `BTN_BIT_PAGE`，触摸点击时因物理 GPIO 为高电平将失效。因此为物理 PAGE 键 ISR 分配独立位 `BTN_BIT_PAGE_EDGE`，保留 `BTN_BIT_PAGE` 给触摸按钮。
- **LVGL 9.6 API 约束**：LVGL 9.6 将 `lv_obj_set_flag` 与 `lv_obj_remove_flag` 标记为 deprecated，新增覆盖层须使用 `lv_obj_set_hidden()` 与 `lv_obj_set_scrollable()` 保持零新增警告。

## 3. 解决方案与设计依据
- **核心改动思路**：
  1. `components/gateway_ui/ui_bsp.c::ui_bsp_buttons_init` 保持 NET/UP/DOWN 为 `GPIO_INTR_NEGEDGE`，将 PAGE 键（GPIO5，不改 `diagram.json`）单独配置为 `GPIO_INTR_ANYEDGE` 绑定 `BTN_BIT_PAGE_EDGE`，并新增 `ui_bsp_read_page_btn_level()`。
  2. `components/gateway_ui/gateway_ui.c::ui_ctrl_task` 在既有 100ms 节拍与边沿唤醒中检测 PAGE 电平：按住 `< 3s` 松开执行原有短按翻页/唤醒语义；按住满 `3s` 立即唤醒屏幕并锁外非阻塞触发一次 `s_maint_window_cb()`，松开不再翻页。
  3. `gateway_ui.h` 新增 `gateway_ui_set_maint_window_cb()`、`gateway_ui_show_passkey(uint32_t)`、`gateway_ui_clear_passkey()`；`show/clear` 仅持 `s_state_mutex` 写入目标状态并 `xTaskNotify(BTN_BIT_PASSKEY_UPDATE)`，由 Core 1 `ui_ctrl_task` 统一执行 `wake_screen()` 与 `lvgl_port_lock -> ui_screen_main_set_passkey_locked()`（在 `lv_layer_top()` 渲染 6 位大号 Passkey 卡片，显示期间暂缓 10s 自动息屏）。
- **备选方案与取舍（Why Not）**：未在 `gateway_ui_show_passkey()` 中由调用线程（Core 0）直接获取 `lvgl_port_lock`，避免跨核持锁竞争及锁顺序反转风险；覆盖层挂在 `lv_layer_top()` 而非仅挂在 `s_scr_main`，保证用户处于 Syslog 页时配对也能看到 Passkey。
- **兼容性与不变量核对**：零改动 `diagram.json` 引脚映射与 `ui_screen_syslog.c`；严格维持 `lvgl_port_lock -> s_state_mutex` 锁顺序与零 Flash 锁嵌套；`ai-workflow/STATES.md` 已同步更新 `gateway_ui`。

## 4. 前后效果与数据对比
| 维度 / 指标 | 改动前 (Before) | 改动后 (After) | 数据来源 / 验证条件 |
|---|---|---|---|
| PAGE 键交互 | `GPIO_INTR_NEGEDGE` 按下即翻页，无长按入口 | `GPIO_INTR_ANYEDGE`：`<3s` 松手翻页/唤醒，`>=3s` 立即触发维护回调且松手不翻页 | 代码核对 + 双配置构建（Wokwi/真机归口 3.4/4.4） |
| Passkey 显示与锁安全 | 无 Passkey 覆盖层接口 | Core 1 `lv_layer_top()` 6 位大字覆盖层，自动唤醒且暂缓息屏，零锁顺序反转 | `default` 与 `default + ble` `idf.py build`（exit 0，零新增警告） |
| `default + ble` 固件体积 | `0x16f080` 字节（43% 空闲） | `0x1787b0` 字节（41% 空闲，含 `lv_font_montserrat_28` 引用） | `idf.py -B build_ble -D SDKCONFIG=build_ble/sdkconfig build` |

## 5. 验证证据与防回归
- **守护测试**：`tests/test_ai_workflow_sync.py::TestAiWorkflowSync::test_states_guard_tests_and_owners_exist`、`tests/test_modbus_protocol.py::TestModbusProtocol::test_kconfig_defaults_and_diagram_alignment`（既有，全部通过）
- **交付验证**：宿主机全量单测 `PASS:UNIT`（32/32）；`default` 与 `default + ble` 双配置 `idf.py build` `PASS:BUILD`（零新增警告）；按键实操归口 3.4 Checkpoint / 4.4 真机验收（`MANUAL`）。
- **衍生沉淀**：无。
