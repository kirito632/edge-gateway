# AI-Workflow v4.6：个人 AI 结对开发规范（esp32-s3-edge-gateway 版）

目标：**规划阶段把不确定的全部确定，最少轮次一次做对，不连锁破坏其他功能**。本文件供人类开发者查阅，AI 执行任务无需读取。

## 对话轮次

| 任务类型 | 打断次数 |
|---|---|
| N 轨直通（无需批准红线、≤2 个手写文件、无歧义、目标文件干净） | 1 次：闸门 2 交付验收 |
| 其余 N 轨（有歧义、3 个以上文件、目标文件已脏） | 2 次：闸门 1 方案+澄清、闸门 2 |
| R 轨（命中“需批准”红线） | 2 次：闸门 1 批准、闸门 2 |

红线分两级：**需批准**（破坏性持久化/分区布局、安全凭据、构建/引脚配置、改旧测试、并发/OTA 边界、规范元文件等）与**仅告知**（新增宿主机单测、修回预期行为的 bugfix、可选 JSON 字段、`MEMORY.md`/`pitfalls/`/`docs/changes/` 落盘与 `STATES.md` 同步），见 `CORE.md` §三。

## 文件结构

| 文件 | 作用 | 加载时机 |
|---|---|---|
| `../AGENTS.md` | 工程不变量（#1~#6）与权威验证命令 | 每个任务必读 |
| `CORE.md` | 流程、双闸门、守则、两级红线、证据标签 | 每个任务必读 |
| `MEMORY.md` | Day 0 定标、不变量落点索引、高频避坑（≤100 行） | 每个任务必读 |
| `STATES.md` | 状态机与错误码契约 + 守护测试/验证方式 | 读索引，命中再读块 |
| `pitfalls/` | 踩坑记录库 | 按模块/标签检索 |
| `../.agents/skills/plan-tasks/SKILL.md` | 版本级 Spec、`tasks.md` 拆解与 5 类测试特征映射规范 | 新建/拆分/审计 `specs/<ver>/` 时加载 |
| `../.agents/skills/review-code/SKILL.md` | 独立对抗代码审查规范（只读找反例、四级分类与 1 轮增量收敛判停） | 用户要求“审核代码”或里程碑 `Review Gate` 时加载 |
| `../.agents/skills/record-change/SKILL.md` | 问题修复/性能优化/功能改动归档规范（写入 `docs/changes/`） | 闸门 2 回复`验收通过`后按需加载 |
| `templates/task_template.md` | 任务卡片（任务状态唯一记录） | R 轨 / ≥3 文件 / 跨会话 / 高风险 |
| `templates/handover_template.md` | 长会话交接卡 | 超过 ~20 轮或换会话时 |
| `reference/high_risk.md` | 高风险流程 / 无 Git 快照 | 高风险或无 Git 时 |
| `reference/evidence.md` | 用例级与命令级差分表、flaky、人工验证 | 测试结果有歧义或非 PASS 时 |
| `reference/recovery.md` | 熔断与脏文件安全回滚规程 | 熔断或回滚时 |
| `examples/STATES_EXAMPLE.md` | 复杂状态机参考范例 | 设计并发/重放状态机时 |
| `../specs/README.md` | 版本级 Spec 活跃索引（`Active Spec`） | 查里程碑进度或规划新版本时 |
| `../tests/test_ai_workflow_sync.py` | 规范与 `AGENTS.md`/文档防漂移守护测试 | 默认宿主机 `unittest` |

## Prompt 范本

**通用任务**（只需写任务和涉及范围）：

> 按 `ai-workflow/CORE.md` 执行。
> 【任务】……　【涉及文件/模块】……（不确定可留空，由 AI 检索）
> 先调查并核对真实依赖与既有测试；若为无歧义 N 轨直接实施并交付，否则给我**方案 + 关键假设 + 澄清清单（带推荐默认与代价）**。

**回复闸门 1**：回 `按默认`（N 轨），或逐条改答案；R 轨回 `同意` / `批准`。

**回复闸门 2**：回 `验收通过`（AI 执行交付说明中列出的落盘：`MEMORY.md` / `pitfalls/` / 活跃 `specs/<ver>/tasks.md` 回勾，若属问题修复、性能优化或功能改动则按 `.agents/skills/record-change/SKILL.md` 归档至 `docs/changes/`）；有未验证项需放行时回 `接受风险：<项>`。

**独立审查（推荐在里程碑 Checkpoint 开新会话执行）**：

> 审核代码：【范围：当前未提交 `git diff` / 指定 commit / 里程碑 `M1`】。
> 按 `.agents/skills/review-code/SKILL.md` 执行只读对抗审查：对照 `AGENTS.md` 与 `STATES.md` 构造反例，宿主机可测疑点须先在临时目录跑出复现证据再标 `CONFIRMED`，并给出是否达到收敛判停线（`CONVERGED`）。

**熔断**：

> 按 `ai-workflow/reference/recovery.md` 熔断：归档补丁、安全回滚、输出假设推翻备忘，回到调查。

变更记录见 [CHANGELOG.md](CHANGELOG.md)。
