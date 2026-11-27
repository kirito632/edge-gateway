# 证据细则（按需读取：测试结果有歧义、出现非 PASS 时）

标签定义见 CORE.md §二。

## 用例级差分（宿主机 `unittest`，用例 ID = `模块.测试类.方法名`）

| 基线 | 交付 | 判定 |
|---|---|---|
| pass | pass | PASS |
| pass | fail / error | REGRESSION |
| pass | skip | 本次相关用例 → NOT_RUN；其他 → REGRESSION（新增 skip 违反守则 7） |
| fail | fail | PRE_EXISTING（仅当检索证明本任务未触碰该用例逻辑且开发者确认；触碰过 → 人工改判 UNKNOWN） |
| fail | skip | UNKNOWN（疑似用 skip 掩盖失败） |
| fail | pass | PASS（附带修复） |
| skip | fail | REGRESSION |
| skip | pass | PASS（由 skip 转通过） |
| skip | skip | 相关用例 → NOT_RUN；无关旧 skip 忽略 |
| 无 | pass | PASS（新增） |
| 无 | fail | REGRESSION（新增用例失败） |
| 无 | skip | NOT_RUN（新增用例被 skip） |
| 有 | 缺失 / ID 变化 | UNKNOWN（不允许静默消失） |

## 命令级差分（`idf.py build` 等固件构建/静态检查命令，按退出码）

| 基线 | 交付 | 判定 |
|---|---|---|
| 0 | 0 | PASS（同时核对零新增编译警告、分区表未溢出） |
| 0 | 非 0 | REGRESSION |
| 非 0 | 非 0 | PRE_EXISTING（需人工确认错误条目未增加；增加 → REGRESSION） |
| 非 0 | 0 | PASS（附带修复） |
| 无此命令 | 任意 | UNKNOWN（无同范围基线） |
| 有 | 交付未运行 | UNKNOWN（缩小了验证范围） |
| 任意 | 超时 / 环境错误（如 `WinError 623`） | NOT_RUN |

`unittest` 命令本身：退出码不在 `{0, 1}`（中断/导入错误/用法错误）或实际运行 `0 tests` → `NOT_RUN`。

## 其他规则
- `error`（用例报错）按 fail 处理；环境错误（缺依赖、受限沙箱 DLL 错误）不算失败，修复环境后重跑，无法修复记 `NOT_RUN`。
- **flaky**：同命令重跑结果不一致 → 附两次结果，先修稳定性或按豁免处理，不直接判回归。
- **缓存与有效性**：交付运行时间须晚于最后一次代码修改；怀疑构建缓存导致失败（如改了 `sdkconfig.defaults` 未重新生成 `sdkconfig`）时，实际执行 `idf.py reconfigure` 或清理后重跑，记录前后输出，不得口头甩锅给缓存。
- **无自动化覆盖场景（嵌入式仿真与真机）**：硬件外设、LVGL 显示/按键、Wokwi 仿真、MQTTX 联调与 OTA 真实回滚验证记 `MANUAL`，不得伪造 `PASS`。`MANUAL` 只能由人执行并记录执行人、环境、观察结果（高风险附日志/截图摘要）。脚本化验证算自动化，不混入人工项。
- **无基线交付**：必须在交付说明写明“无基线，不能证明无回归”，开发者确认后放行。
