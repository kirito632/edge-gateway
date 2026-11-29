# 任务卡片 — `<YYYYMMDD-slug>`

> **触发规则**：R 轨、预计改 ≥3 个手写文件、跨会话、高风险或显式要求留档时，闸门 1 落盘至 `.ai-tasks/<task_id>/task.md`。
> 本卡片是任务状态的**唯一**记录（不另建 `status.json`）；项目里程碑进度仍以 `specs/README.md` 指向的活跃 `specs/<ver>/tasks.md` 为准。
> 保持简短，不适用写“无”；验收判定规划期填 `PENDING`，交付时只能填 CORE.md 的 6 个证据标签。

## 1. 元信息（Step 1）
- 任务 / 日期 / 关联 `specs/<ver>/tasks.md` 编号：
- 轨道：`R` / `N`　高风险：是/否（原因）　验证范围：`smoke` / `full`
- 状态：`planned | approved | implementing | verifying | blocked | complete`
- `plan_version`：1　`approved_version`：—
- 目标文件（含新增）：
- 命中（MEMORY / STATES / pitfalls）：

## 2. 调查与影响面（Step 2）
- 依赖与测试检索（含动态入口、受影响既有测试）：
- 外部契约/环境核对（ESP-IDF/LVGL API、Kconfig、Flash/NVS 历史兼容）：
- 关键 `[AI假设]` 与未检索盲区：
- 基线命令 / 结果（`unittest` 用例数与失败 ID、`idf.py build` 状态与告警）：
- 快照：`HEAD=…`；开始前已脏的目标文件：…；`pre_task.patch`：有/无；`git stash create` SHA：…

| # | 被波及功能/调用方 | 必须保持不变的行为 | 保护方式（用例 ID/构建/人工/未验证） |
|---|---|---|---|
| | | | |

## 3. 方案与澄清（Step 3 闸门 1）
- 改动 / Out-of-Scope / 需修改既有测试（如有）/ `STATES.md` 是否同步：
- 状态/并发/恢复（或输入/输出与不变量）：
- 红线：需批准项（编号）/ `[告知]` 项：

| # | 问题 | 推荐默认 | 不选默认的代价 | 开发者回答 |
|---|---|---|---|---|
| | | | | |

## 4. 验收清单与批准记录
| # | 级别(CRITICAL/NORMAL) | 验收条件（需求/失败分支/影响面行#） | 验证手段 | 判定 | 证据 |
|---|---|---|---|---|---|
| 1 | CRITICAL | | | PENDING | |

- 批准时间：　开发者原话：　冻结范围（文件清单）：

## 5. 变更、尝试与交付（Step 4~5）
- 变更历史（新事实 → `plan_version` 变化）/ 新增文件与测试登记：
- 失败尝试（`# | 假设 | 结果 | 补丁路径`；累计 4 次熔断）：
- 交付：验证结果摘要 / 豁免原话 / `git diff --stat` 与冻结范围对照 / `STATES.md` 同步
- 验收后落盘清单（原文）：`MEMORY.md` / `pitfalls/` / 活跃 `specs/<ver>/tasks.md` 回勾编号 / 待归档路径 `docs/changes/YYYYMMDD-<slug>.md`（如适用）
