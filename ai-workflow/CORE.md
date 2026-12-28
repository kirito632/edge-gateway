# AI-Workflow CORE v4.6

> 个人开发 + AI 结对（`esp32-s3-edge-gateway` 本地化版）。目标：**规划期消除不确定性，最少轮次一次做对，不连锁破坏其他功能**。
> 本文件是每个任务流程与守则的**主入口**（配合 `AGENTS.md`、`MEMORY.md`、`STATES.md` 索引与 `pitfalls/` 命中项）；其余文件按文末「按需加载表」读取。
> **路径约定**：规范位于 `ai-workflow/`；任务留档位于项目根 `.ai-tasks/<YYYYMMDD-slug>/`（已 gitignore）；验收后工程变更归档位于 `docs/changes/`（纳入 Git）。
> **优先级**：项目根 `AGENTS.md`（不变量 #1~#6 与验证命令）> 本文件 > 其余 `ai-workflow/` 文件。本规范只**引用** AGENTS 不变量编号，不复述其内容。

## 一、流程（5 步，最多 2 个对话闸门）

```text
Step 1 加载上下文
Step 2 调查（依赖与测试 · 外部契约 · 影响面 · 假设 · 基线 · 快照）
Step 3 方案 + 澄清清单  ══ 闸门 1：一次问完（N 轨直通可跳过） ══
Step 4 实施（契约文件 STATES.md 随代码同步）
Step 5 交付核对         ══ 闸门 2：验收 → 验收后落盘 ══
```

闸门 1 之后不得零散追问，除非出现「新事实」或「新红线」（见 §五）。

### Step 1 加载上下文
1. 读 `AGENTS.md` 与 `ai-workflow/MEMORY.md`。若 `status: uninitialized`，不阻断流程，先自动探测项目信息生成草案合并进闸门 1 确认。
2. 读 `ai-workflow/STATES.md` 索引，只读本任务命中的模块登记块。
3. 按模块名/文件名/标签检索 `ai-workflow/pitfalls/`（单行避坑在 `MEMORY.md` §三，仅复杂故障建独立文件）。
4. **留档策略**：R 轨、预计改 ≥3 个手写文件、跨会话、高风险或开发者要求留档时，闸门 1 按 `templates/task_template.md` 落盘 `.ai-tasks/<YYYYMMDD-slug>/task.md`。**进度主记录见 `specs/README.md` 指向的活跃 `specs/<ver>/tasks.md`**：`task.md` 只引用其任务编号，任务状态与方案版本只记在 `task.md`（不另建 `status.json`）。
5. 确认无其他进程、保存即格式化或监听构建同时改写目标文件。

### Step 2 调查（禁止脑补，能自查的不问人）
1. **依赖与既有测试检索**：优先用 `git grep -n`（自动跳过 `.gitignore` 中的 `build/`、`managed_components/` 等海量第三方代码）或 `Select-String` 全库检索拟改符号；**动态入口单独查**（Kconfig 宏、MQTT 指令名/主题、FreeRTOS 回调/任务入口、`partitions.csv` 分区名、`diagram.json` 引脚配置）。同时检索 `tests/` 既有测试，判断旧测试是否会因需求失效。
2. **外部契约与环境核对**：涉及 ESP-IDF / LVGL API、Kconfig 选项、Flash 存储结构体兼容（历史 `cache`/`syslog`/NVS 数据能否被新代码解析）或 Wokwi 仿真参数时，必须读实际源码/头文件/配置或实测，禁止凭记忆假设。
3. **影响面清单**：由检索结果归纳被波及的功能/调用方，每条标注保护方式（用例 ID / `idf.py build` / Wokwi 人工步骤 / 未验证）。
4. **假设与盲区**：列出关键 `[AI假设]`（依据、推翻条件）与未检索/未验证范围。
5. **基线（交付范围决定基线范围）**：
   - 先判定交付验证范围：R 轨、高风险、跨组件改动、触及 `partitions.csv`/`sdkconfig.defaults`/`main/`/`components/` 公共头文件 → **full**（`python -m unittest discover -s tests -v` + `idf.py build`）；仅改宿主机单测或纯文档 → **smoke**（对应单测子集或跳过固件构建）。
   - **基线必须与交付同范围**：交付要跑 full，基线就跑 full（记录命令、退出码、宿主机单测总数与失败用例 ID、固件构建零新增警告情况）。
   - 跑不了写“无基线”及原因（如受限沙箱触发 `WinError 623`），此后失败按 `UNKNOWN` 处理。
6. **快照（回滚依据）**：记录 `HEAD` 与 `git status --short`。目标文件**在任务开始前已有未提交修改**时：
   - 不提前停下提问，把处理选项（跳过 / 仅改目标行 / 先由开发者提交或暂存）合并进闸门 1 一次确认；
   - 选择“仅改目标行”时，先保存 `git diff -- <targets>` 至 `.ai-tasks/<id>/pre_task.patch`，并记录 `git stash create` 返回的 SHA（不改动工作区）；
   - 此类文件**禁止**用 `git restore` 回滚（会抹掉开发者原有修改），只能反向应用 AI 补丁（见 `reference/recovery.md`）。
   - 无 Git 项目按 `reference/high_risk.md` §3 做副本。

### Step 3 方案 + 澄清清单（闸门 1）
**轨道**（红线分级见 §三）：
- **R 轨**：命中任一「需批准」红线、需修改/删除既有测试或夹具、或红线不确定 → 停在闸门 1 等“同意/批准”，并建 `task.md`。
- **N 轨直通**：`MEMORY.md` 已 `initialized`；无「需批准」红线；不改旧测试；无需求歧义；目标文件开始前干净；预计改动 **≤2 个手写文件**；验收标准可由需求直接推导 → 用 3~5 行简述方案（**必须列出文件清单与 `[告知]` 项**）后直接实施，仅在闸门 2 交付一次。**该简述即冻结范围**。
- **其余 N 轨** → 停在闸门 1 等一次回复；≥3 个手写文件时建 `task.md`。
- **高风险**（与轨道正交，叠加执行 `reference/high_risk.md`）：改 Flash 持久化格式/分区布局/NVS 语义、改双核并发/看门狗/OTA 回滚逻辑、破坏性 MQTT 协议变更、或改 **≥6 个手写文件**（与 `plan-tasks` 单任务 `≤5` 个手写文件上限衔接）。

停在闸门 1 时输出**一份**消息：
1. **方案**：改哪些文件（含 `STATES.md` 是否需同步）、怎么改、Out-of-Scope、是否需改既有测试、`[告知]` 项。
2. **关键假设与盲区**：`[AI假设]`、外部契约核对结果、未验证范围。
3. **影响面与保护方式**。
4. **澄清清单**（**能靠读代码/跑命令自查的事实禁止提问**；每题给选项 + 推荐默认 + 不选默认的代价）：需求歧义与边界/失败/并发期望；哪些行为必须不变；红线决定 / 旧测试修改报批 / 脏目标文件处理 / `MEMORY.md` 草案确认（如涉及）。
5. **验收清单**：每条 = 条件 + 验证手段（至少 1 条 CRITICAL）；影响面每行须覆盖或标为未验证风险。
6. **验证范围**：smoke/full 及基线结果摘要。

开发者回复后冻结范围（N 轨“按默认”，R 轨“同意/批准”）；有 `task.md` 时写入批准记录并令 `approved_version = plan_version`。

### Step 4 实施
1. 遵守 §四；只改冻结范围内文件，新增文件先登记。
2. **契约同步**：状态机/错误码/跨模块契约有增删改时，`STATES.md` 登记块与索引**与代码同一批修改**（属于冻结范围，须在方案中列出）；若架构演进重命名或替换了 `AGENTS.md` / `MEMORY.md` / `.agents/skills/` 引用的顶层锁名、结构体或组件目录，须在闸门 1 同步报批红线 #7 一并更新（由 `test_ai_workflow_sync.py` 自动守护）。
3. 遇「新事实」或「新红线」→ **停止编码**，走 §五。N 轨直通若需超出简述的文件清单、或发现要改旧测试 → 视为新事实，升级为闸门 1。
4. 熔断：同一根因假设连续 2 次修复失败，**或**本任务累计 4 次失败尝试（不论假设是否相同）→ 读 `reference/recovery.md`。

### Step 5 交付核对（闸门 2）
1. **重跑验证**：用与基线同范围的命令（宿主机 `unittest` 目标可为超集；固件变动跑 `idf.py build`；不用缓存；0 tests / 全 skip = `NOT_RUN`）。对比基线按 `reference/evidence.md` 判定：`REGRESSION` **必须修复，不可豁免**。
2. **自检**：逐行核对验收清单与影响面，标 §二 证据标签；`git diff --stat` 对照冻结范围，列出越界、测试/配置改动、`STATES.md` 是否已同步。
3. **交付说明**（有 `task.md` 则同步）：
   - 验收与影响面逐条结果 + 证据（命令输出摘要/用例 ID/构建摘要）；
   - 未验证风险、`PRE_EXISTING` 与可豁免项（含需人工执行 Wokwi/MQTT 联调的 `MANUAL` 项；开发者回“接受风险：<项>”才放行，AI 记录原话，不得代写）；
   - **验收后落盘清单**：将写入 `MEMORY.md` / `pitfalls/` 的原文、活跃 `specs/<ver>/tasks.md` 将回勾的任务编号（如适用；问题修复、性能优化或功能改动另标待归档路径 `docs/changes/YYYYMMDD-<slug>.md`，不在验收前预写正文）；
   - 推荐 git 提交命令（不自动 commit/push）。
4. **阻断条件**：`REGRESSION`、CRITICAL 未通过、未豁免的 `UNKNOWN`/`NOT_RUN`/`MANUAL`、未处理的待确认项、契约变更未同步 `STATES.md`。
5. **验收后落盘**：开发者回“验收通过”后，AI 仅执行第 3 点清单中已列出的写入（`MEMORY.md`、`pitfalls/`、活跃 `specs/<ver>/tasks.md` 回勾），若属问题修复、性能优化或功能改动则按需读取 `.agents/skills/record-change/SKILL.md` 生成 `docs/changes/YYYYMMDD-<slug>.md`，不再单开确认轮次；有 `task.md` 时状态置 `complete`。

## 二、证据标签（只用这 6 个）

| 标签 | 含义 | 阻断 |
|---|---|---|
| `PASS` | 实际运行通过（附命令/用例） | 否 |
| `REGRESSION` | 基线通过但交付失败，或新增用例失败 | 是，不可豁免 |
| `PRE_EXISTING` | 基线已失败，且确认未触碰相关逻辑 | 否，需开发者确认 |
| `UNKNOWN` | 无同范围基线/用例改名删除/无法归因 | 是，可豁免 |
| `NOT_RUN` | 未运行（环境错误、超时、0 tests、相关用例 skip），附原因 | 是，可豁免 |
| `MANUAL` | 人工执行（如 Wokwi/真机/MQTTX），附人/环境/结果/证据；**AI 不得代填** | 未做则阻断，可豁免 |

差分细则与歧义处理见 `reference/evidence.md`。

## 三、红线（两级）

**需批准（命中任一 → R 轨）**：
1. **可见行为**：有意改变设备串口/MQTT 指令契约、LVGL 界面/按键交互或遥测 JSON 结构。修回预期行为、需求原文已明确的目标行为不算。
2. **数据与持久化**：对 `cache`/`syslog` 二进制结构体（`cache_entry_v3_t`/`cache_entry_t`/`syslog_entry_t`）、Flash 分区表（`partitions.csv`）、NVS 持久化命名空间与原子 Blob 契约（`"gw_cfg"`/`"gw_net"`/`"gw_sys"`/`"gw_sec"`）做**破坏性**变更，或触及不变量 #2、#3、#5 的存储/回滚布局。
3. **安全与凭据边界**：Wi-Fi/MQTT 认证、TLS/HTTP OTA 安全策略、日志脱敏、敏感文件（清单见 `MEMORY.md`）。
4. **外部服务与网络依赖**：改变默认 Broker、OTA 远端地址策略或引入需真实外网才能运行的默认单测。
5. **依赖与工程配置**：`idf_component.yml`、`dependencies.lock`、`CMakeLists.txt`、`sdkconfig.defaults`、`Kconfig.projbuild`、`diagram.json`（引脚映射与外设配置）；**修改或删除**既有测试与夹具。
6. **架构与并发边界**：不变量 #1、#4、#5、#6 的实现口径；双核亲和性、任务栈大小、TWDT/ISR、互斥锁/队列边界与公共头文件 API 签名。
7. **规范元文件**：改 `AGENTS.md`、`CORE.md`、`reference/`、`templates/`、红线或验证命令列表。

**仅告知（不改变轨道，须在方案/交付中以 `[告知]` 列出）**：
- 新增宿主机测试用例（不修改/删除既有测试）；
- 修回预期行为的 bug fix（不改契约与配置）；
- MQTT JSON 响应或遥测**新增向后兼容的可选字段**；
- `MEMORY.md`/`pitfalls/` 内容更新、`docs/changes/` 归档（按 Step 5.5 落盘）与 `STATES.md` 随代码同步。

拿不准属于哪一级 → 按需批准处理。

## 四、开发守则（9 条）

1. **最简实现**：不写非必要的抽象、“以后可能用”的接口；注释只写“为什么”。
2. **标准库与 IDF 原生优先**：引入新托管组件/外部依赖属红线 5，需说明原因与 Flash/RAM 影响。
3. **安全与脱敏**：不硬编码生产 Wi-Fi 密码/密钥/Token/内部地址；日志不输出敏感信息；`MEMORY.md` 所列敏感文件 AI 不改写、不进快照。
4. **不吞错误**：禁止忽略关键 `esp_err_t` 返回值或宽泛捕获后静默继续；边界快速失败并记录合适级别日志。
5. **最小侵入**：改动限于冻结范围；禁止顺手重构、全文件格式化、大文件全量重写或用 `// ...其余不变` 占位；新增文件先登记。
6. **换行与编码**：保持目标文件原有换行符（LF/CRLF）；UTF-8 无 BOM；Windows PowerShell 5.1 读写 UTF-8 显式指定 `-Encoding utf8`。**禁止用 PowerShell 双引号字符串写入含反引号的 Markdown**（`` `a``、`` `n`` 等会被转义成控制字符），改用编辑工具或单引号/Python。
7. **诚信验证**：不得弱化断言、改预期、加 `skip` 或用吞错伪造绿灯；不缩小测试范围、不复用无效缓存；修改/删除既有测试、配置、夹具须先报批（新增用例允许）。
8. **宿主适配**：先探测 OS 与 shell 再给可执行命令，不依赖未说明的环境变量或 cwd；Windows 下运行 `idf.py build` 注意激活 ESP-IDF 环境与沙箱限制。
9. **破坏性操作隔离**：未经批准不做擦除分区表策略变更、破坏性迁移或非构建缓存清理；**禁止全仓库清理命令**（`git restore .`、`git checkout -- .`、`git reset --hard`、`git clean -fd`、`git stash`（会改动工作区；`git stash create` 除外）、递归删除项目根）。

## 五、变更控制（批准之后）

- **新事实**判据：与冻结范围的文件清单、公共契约、验收条件、红线级别任一项不一致；仅实现细节调整不算。→ 停止编码，一次性汇报原方案、新事实、影响与新澄清问题；有 `task.md` 时 `plan_version` +1。
- **新增需批准红线 / CRITICAL 验收变化** → 重新批准后方可进入 Step 5；仅告知级变化记录并告知即可继续。

## 六、长会话交接与局限

- **交接**：超过约 20 轮、上下文接近上限或出现重复提问/矛盾时，按 `templates/handover_template.md` 写交接卡；新会话先核对现场（`HEAD`/`git status`/目标文件），不一致先对齐，禁止直接写代码。
- **局限**：快照与回滚只降低误覆盖风险；未保存缓冲区、并行修改、符号链接、生成文件仍可能造成差异，异常时停止自动恢复交开发者。

## 按需加载表

| 触发条件 | 读取 |
|---|---|
| 每个任务 | `AGENTS.md`、`ai-workflow/CORE.md`、`MEMORY.md`、`STATES.md` 索引、`pitfalls/` 命中项 |
| R 轨 / 改 ≥3 手写文件 / 跨会话 / 高风险 / 显式留档 | `templates/task_template.md` |
| 高风险 / 无 Git | `reference/high_risk.md` |
| 测试结果有歧义、出现非 PASS | `reference/evidence.md` |
| 熔断、回滚、放弃任务 | `reference/recovery.md` |
| 新增/修改状态机或错误码 | `STATES.md` 登记模板（复杂并发参考 `examples/STATES_EXAMPLE.md`） |
| 新建/拆分/审计里程碑 `specs/<ver>/tasks.md` | `.agents/skills/plan-tasks/SKILL.md`（与 `specs/README.md`） |
| 开发者要求“审核代码/审查实现/Code Review”或里程碑 `Review Gate` | `.agents/skills/review-code/SKILL.md`（独立只读反例举证与收敛判停） |
| 开发者回复“验收通过”且属问题修复/性能优化/功能改动 | `.agents/skills/record-change/SKILL.md`（归档至 `docs/changes/`） |
| 交接 | `templates/handover_template.md` |
