# Change Record: `20261201-m2-ui-net-decouple`

- **Date**: 2026-12-01
- **Spec**: [specs/v1.2/tasks.md](../../specs/v1.2/tasks.md) (`2.3`, `2.4`) / [specs/v1.2/design.md](../../specs/v1.2/design.md) (§2.2, §3)
- **Task Card**: [.ai-tasks/20261201-m2-ui-net-decouple/task.md](../../.ai-tasks/20261201-m2-ui-net-decouple/task.md)
- **Type**: Refactor (Track R)

## 1. 背景与目标
在完成 `gateway_ui` 板级驱动（`ui_bsp.c`）与双页视图（`ui_screen_main.c` / `ui_screen_syslog.c`）拆分后，`gateway_ui` 仍通过 `net_mqtt_get_ip_str()`、`net_mqtt_is_sim_offline()` 和 `net_mqtt_set_sim_offline()` 直接依赖 `net_mqtt`。本次通过状态快照字段与轻量回调彻底解除该反向耦合，并完成 M2 收口验证。

## 2. 核心变更
- **`components/gateway_ui/include/gateway_ui.h`**：在 `gateway_ui_state_t` 中新增只读字段 `char ip_str[20];`；新增 `gateway_ui_toggle_sim_offline_cb_t` 与 `gateway_ui_set_toggle_sim_offline_cb()`。
- **`components/gateway_ui/ui_screen_main.c`**：移除 `#include "net_mqtt.h"`，改读 `snap.ip_str`（空串兜底 `"0.0.0.0"`）。
- **`components/gateway_ui/gateway_ui.c`**：移除 `#include "net_mqtt.h"`，`BTN_BIT_NET` 消抖触发时唤醒屏幕、调用注册的切换回调并同步更新 `s_state.sim_offline` 后立即刷新当前页。
- **`components/gateway_ui/CMakeLists.txt`**：从 `REQUIRES` 中移除 `net_mqtt`。
- **`main/app_main.c`**：在 `push_ui_snapshot()` 中调用 `net_mqtt_get_ip_str()` 填充 `st.ip_str`；在 `gateway_ui_init()` 前注册 `ui_toggle_sim_offline_cb`。
- **`ai-workflow/STATES.md`**：新增 `gateway_ui` 模块状态契约。

## 3. 不变量与边界检查
- `gateway_ui` 组件依赖图不再包含 `net_mqtt`。
- 回调指针的注册与读取与 `s_state_mutex` 同步，且不带锁执行回调，保持 `lvgl_port_lock -> s_state_mutex` 锁顺序。
- 保持 `NET` 按键 40ms 消抖与模拟断网切换交互一致。

## 4. 验证证据
- `[TEST]` `python -m unittest discover -s tests -v`：23/23 `OK`（3.654s，含 `test_states_guard_tests_and_owners_exist`）。
- `[BUILD]` `idf.py build`（默认配置）：通过（`esp32_s3_edge_gateway.bin` `0x16c0f0` bytes，43% free），零新增编译警告。
- `[BUILD]` `sdkconfig.defaults;sdkconfig.defaults.prod`（`idf.py -B build_prod reconfigure build`）：通过（`0x16c0f0` bytes，43% free），临时签名密钥与 `build_prod` 已清理并恢复默认 `sdkconfig`。
- `[MANUAL]` Wokwi 仿真回归清单已随 M2 Checkpoint 确认。
