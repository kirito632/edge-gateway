# 工程改动与问题修复归档 (`docs/changes/`)

本目录按时间顺序存放经用户**验收通过**的工程改动记录（纳入 Git 版本管理），聚焦**问题定义、排查归因、方案取舍依据与前后实测对比**。

## 归档约定

- **文件命名**：`YYYYMMDD-<slug>.md`（例如 `20261127-dual-ota-rollback.md`）
- **记录范围**：仅归档 **`bugfix`（问题修复）**、**`perf`（性能优化）** 与 **`feature`（功能改动）**；纯格式调整、注释修改或工作流元配置微调不在此建档。
- **触发时机（回调式按需加载）**：编码与调试阶段不预加载模板；仅在开发者回复 **`验收通过`** 后，由 Agent 按需读取 [`.agents/skills/record-change/SKILL.md`](../../.agents/skills/record-change/SKILL.md) 生成归档文档（由 `ai-workflow/CORE.md` Step 5.5 触发）。
- **职责边界**：
  - `docs/changes/`：按**改动事件**完整记录前因后果、方案对比与前后实测数据；
  - `ai-workflow/pitfalls/`：仅沉淀跨任务易重复踩的简短避坑规则；
  - `ai-workflow/STATES.md`：维护模块当前生效的状态机与跨模块契约。
