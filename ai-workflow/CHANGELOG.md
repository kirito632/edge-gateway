# 变更记录

## v4.6（2026-12-27）
- **渐进式独立代码审查、五类测试特征映射与规范符号存活守护**：新增按需加载 Workspace Skill `.agents/skills/review-code/SKILL.md`（仅在显式要求“审核代码/审查实现/Code Review”或里程碑 `Review Gate` 时激活；确立只读零污染铁律、临时探针反例举证制、`CONFIRMED/LIKELY/RISK/FALSE_POSITIVE` 四级分类、优先做减法消状态原则及“1 轮增量复审即封版”的收敛判停线）；升级 `.agents/skills/plan-tasks/SKILL.md`（新增 5 类测试按改动特征强制映射矩阵、里程碑 `Review Gate` 开发者分阶段提交卡点，并同步 `ble_gateway` 与三把独立锁现状）；全量对齐 `AGENTS.md`、`MEMORY.md` §二与 `CORE.md` 至 `v1.5` 代码现状（消除硬编码活跃版本号、`s_flash_mutex` 与 `s_last_puback_msg_id` 历史漂移，统一高风险文件阈值为 `≥6`、红线 #2 纳入 `"gw_net"`）；`STATES.md` 登记模板新增 `核心不变量` 字段；`tests/test_c_host_suite.py` 新增 `HOST_C_SANITIZE` 自适应 ASan+UBSan 探针；`tests/test_ai_workflow_sync.py` 新增单一活跃版本防硬编码断言与规范 C 符号/组件源码存活校验，彻底杜绝规范假绿灯。

## v4.5（2026-11-29）
- **上游版本级 Spec 规划体系与规范守护测试**：新增按需加载 Workspace Skill `.agents/skills/plan-tasks/SKILL.md` 与版本索引 `specs/README.md`（声明唯一 `Active Spec`，冻结 `v1.0` 基线、预置 `v1.1` 活跃骨架），分离 `Offline Gate`（宿主机 `unittest` + `idf.py build`）与 `Hardware/Sim Gate`（Wokwi/真机/MQTTX）；在 `AGENTS.md` 补齐「按需加载与闸门 2 回调」顶层硬约束；`CORE.md`、`STATES.md`、`README.md`、`templates/task_template.md` 统一升至 `v4.5` 并接入活跃 `specs/<ver>/tasks.md`；新增离线守护测试 `tests/test_ai_workflow_sync.py` 自动防止规范漂移与控制字符混入。

## v4.4（2026-11-27，对齐并适配 esp32-s3-edge-gateway）
- **验收后按需归档（回调式加载）**：新增 Workspace Skill `.agents/skills/record-change/SKILL.md` 与 Git 追踪目录 `docs/changes/`。编码与等待验收期间不加载模板、不预写正文；仅当开发者回复`验收通过`且任务属问题修复（`bugfix`）、性能优化（`perf`）或功能改动（`feature`）时，按需生成 `docs/changes/YYYYMMDD-<slug>.md`（严禁编造数据、严格脱敏）。`CORE.md` Step 5.5 与按需加载表同步接入单行引用。
- **权威入口升级**：充实项目根 `AGENTS.md`（工程不变量 #1~#6 与标准验证命令），确立 `AGENTS.md > CORE.md > 其余 ai-workflow/` 优先级；`MEMORY.md` §二改为不变量落点索引，不再重复复述；`STATES.md` 索引列改用“守护测试 / 验证方式”并与代码在 Step 4.2 同批修改。
- **安全回滚与脏文件保护**：开始前已脏的目标文件记录 `pre_task.patch` + `git stash create` SHA，回滚禁止 `git restore`，改用 `git apply -R` 反向应用 AI-only 补丁；禁止清单新增 `git stash`。
- **流程与红线加固**：
  - N 轨直通补齐“≤2 个手写文件”上限，简述须列文件清单与 `[告知]` 项且即冻结范围；
  - 取消 `ai-workflow/` 元文件冻结豁免，新增红线 7（规范元文件）；红线拆分为「需批准 / 仅告知」两级；
  - 高风险与轨道解耦，移除 `status.json`，将 `plan_version`/`approved_version` 并入 `task.md`；
  - 熔断增加“本任务累计 4 次失败尝试”上限；明确“新事实”判据与验收后落盘限定范围；
  - 检索默认改用 `git grep -n`（自动跳过 `build/`、`managed_components/`）；守则 6 补充 Windows PowerShell 双引号反引号转义陷阱；`evidence.md` 补全用例级与命令级差分表。

## v4.1（2026-11-22）
- **精简上下文**：将 `DEV_RULES.md` 合并进 `CORE.md` §四并移除冗余文件；统一 `aios-personal/` 与 `.aios_tasks/` 路径基准；`README.md` 定位为人类接入指南，AI 无需读取。
- **规划期消歧加固**：Step 2 增加“受影响既有测试检索”和“外部契约/环境实测核对”；闸门 1 强制暴露关键 `[AI假设]`、盲区及澄清项“不选默认的代价”；禁止提问可自查的事实。
- **减少对话轮次**：
  - `uninitialized` 时允许 AI 先探测生成 `MEMORY.md` 草案，合并进闸门 1 确认；
  - Git 工作区脏不再在 Step 2 提前打断，合并进闸门 1；
  - 新增 N 轨直通规则（无歧义、不改旧测试、无脏工作区冲突时直接实施，1 轮到闸门 2）；
  - 明确 `STATES.md` 交付前同步更新，`MEMORY.md` / `pitfalls/` 在闸门 2 回复“验收通过”时顺手落盘。
- **按需留档与去重**：普通单会话任务免建 `task.md`（不双写磁盘）；`baseline/files/` 与 `manifest.json` 仅限无 Git 项目；`handover_template.md` 在 Git 项目改用 `HEAD` + `git diff --stat`。

## v4.0（2026-11-22）
- WORKFLOW.md 拆为 `CORE.md` + `reference/`；新增闸门 1、影响面清单、6 个证据标签。

## v3.1 及更早
- v3.1（2026-11-21）：status.json 状态机、变更控制、预授权、测试可靠性要求。
- v3.0：基线前移、`.aios_tasks/` 产物目录、用例级差分、双轨审批、命令指纹。
- v2.0：五步法、差分词表、熔断上限。　v1.0：四步法。
