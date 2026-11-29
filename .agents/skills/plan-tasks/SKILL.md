---
name: plan-tasks
description: >-
  Plans, splits, audits, or refactors version-level engineering specs and task
  checklists under specs/<version>/ (design.md + tasks.md). Load ONLY when
  creating a new milestone roadmap, auditing existing specs/<version>/tasks.md
  for granularity, redlines, or code alignment, or splitting oversized tasks.
  Do NOT load during routine single-task implementation.
---

# 版本级 Spec 与 Task 清单规划规范 (Plan Tasks)

本 Skill 规范 **`specs/<version>/` 里程碑级需求拆解与任务清单编写**，补齐「版本规划期 → 单任务执行期 → 验收归档期」三段式闭环的上游入口。日常编码期间**不加载**，仅在新建版本计划、审计既有 `tasks.md` 或拆解复杂里程碑时按需读取。

## 1. 体系分工与单一事实源

| 层级 | 载体路径 | 职责边界 | 生命周期 |
|---|---|---|---|
| **活跃版本索引** | `specs/README.md` | 声明唯一当前活跃 `Active Spec` 与历史冻结版本台账 | 随大版本切换更新（Git 追踪） |
| **版本设计文档** | `specs/<ver>/design.md` | 问题背景、代码级/硬件级根因分析、备选方案取舍（Why Not）、跨模块排雷推演 | 规划期编写，重大方案演进时补充（Git 追踪） |
| **版本任务清单** | `specs/<ver>/tasks.md` | 纯目标态执行 Checklist（原子边界、元数据、双层验收门禁、完成勾选） | 随子任务验收逐项回勾，完结后冻结（Git 追踪） |
| **单任务运行卡** | `.ai-tasks/<id>/task.md` | 单次对话闸门 1 调查快照、基线、澄清与冻结文件清单（引用 `tasks.md` 编号） | 单任务临时状态（已 gitignore） |
| **验收改动归档** | `docs/changes/YYYYMMDD-<slug>.md` | 验收通过后记录真实排查链路与实测前后对比数据（见 `record-change` Skill） | 验收通过后落盘（Git 追踪） |

## 2. 规划前必做的代码与硬件对齐调查（禁止凭空拆任务）

落笔编写或修订 `specs/<ver>/tasks.md` 前，必须对照真实代码与硬件配置核验以下 5 项约束：

1. **ESP-IDF 组件依赖边界**：拟新增或修改的模块必须落在 `main/` 与 `components/{modbus_rtu,edge_storage,edge_ota,net_mqtt,gateway_ui}` 清晰边界内，检查对应 `CMakeLists.txt` 的 `REQUIRES` / `PRIV_REQUIRES`，严禁引入循环组件依赖或未评估 Flash/RAM 开销的托管组件。
2. **持久化与分区布局影响**：
   - 修改 `cache_entry_t`、`partitions.csv`、NVS `"gw_cfg"` 键或 OTA 分区策略时，必须识别属「向后兼容扩展（告知级）」还是「破坏性变更（红线 #2）」，并核对 `edge_storage` 偏移假设与历史数据迁移/回退路径；
   - 改变任一模块状态机、错误码或 MQTT JSON 契约时，必须把 `ai-workflow/STATES.md` 同步纳入子任务。
3. **双核、看门狗与并发安全**：
   - 核对 Core 1（`sensor_poll` / LVGL UI）与 Core 0（`mqtt_upload` / 离线补传 / `edge_ota_task`）亲和性、任务栈预算、`<= 500ms` 分片等待喂狗（TWDT 20s）及互斥锁/队列（`s_flash_mutex`、`s_pub_mutex`、`s_cmd_queue`、`s_ota_lock`）临界区边界；
   - 核对 Wi-Fi/MQTT 凭据与 TLS/HTTP OTA 边界，严禁将生产密钥硬编码进源码或默认配置。
4. **硬件、Kconfig 与仿真三方对齐**：
   - 涉及引脚、外设、PSRAM 或 Flash 尺寸时，必须核对 `partitions.csv`、`sdkconfig.defaults`、`main/Kconfig.projbuild` 与 `diagram.json`（Wokwi 引脚映射）四者一致，且保持 `CONFIG_SPIRAM_IGNORE_NOTFOUND=y` 优雅降级。
5. **验证链路可达性**：
   - 检查可宿主机单测的纯逻辑（如环形缓存、协议编解码、状态机解析）是否同步补充到 `tests/` 纳入 `python -m unittest discover -s tests -v`；涉及固件变更的必须覆盖 `idf.py build`（零新增警告与分区余量检查）。

## 3. 子任务编写 6 条硬约束

1. **设计推演与执行指令彻底分离**：
   - `tasks.md` **只写最终确定的目标态与边界约束**，严禁堆叠 `> [设计修正] 原方案问题 → 改为……` 等历史纠偏过程；所有根因分析与方案对比一律放入同目录 `design.md` 并用相对链接指向。
2. **控制爆炸半径（≤ 5 个手写文件）**：
   - 单个叶子子任务修改/新增的**手写源文件原则上不超过 5 个**（`sdkconfig` 自动生成物、`dependencies.lock` 与纯文档同步单列说明，不计入手写配额）；
   - 若一项能力同时涉及「底层存储/分区/协议契约改造」与「多组件业务消费/UI 展示」，必须拆分为前后有序的两个子任务，确保每步可独立编译验证与安全回滚。
3. **重机制不变量，禁锁死未经实测的魔法常数**：
   - 在 `Spec` 与验收条件中规定**机制不变量与方向性指标**（如“不触发 TWDT 复位、断网补传 At-Least-Once 不丢不重、Flash 擦写次数下降”），禁止将未经真实仿真/实测验证的启发式数值写死为硬性验收标准。
4. **对齐 `ai-workflow` 元数据**：
   - 每个叶子任务必须显式声明：`Track`（`N` 或 `R`）、`Redlines`（命中的 `CORE.md` §三红线编号 `#1`–`#7`，无则写 `none`）、`Verify`（`smoke` 或 `full`）以及 `Depends on`（前置子任务编号，无则写 `none`）。
5. **严格分离 `Offline Gate` 与 `Hardware/Sim Gate`**：
   - **`Offline Gate`（必过门禁）**：零外网、零真机依赖，绑定 `python -m unittest discover -s tests -v` 与/或 `idf.py build`（零新增警告），作为单任务 `CORE.md` 闸门 2 的自动 `PASS` 判据；
   - **`Hardware/Sim Gate`（仿真/真机实测门禁，按需）**：涉及 Wokwi 仿真（`diagram.json` + `wokwi.toml`）、MQTTX 下行联调、OTA 回滚演练或真机功耗/串口压测的目标，单独列在 `Hardware/Sim Gate` 行（对应 `MANUAL` 证据）并注明归口节点（如“在本里程碑 Checkpoint 统一联调”），避免阻塞日常编译交付。
6. **里程碑收口 Checkpoint**：
   - 每个里程碑（或每 3–4 个强耦合子任务后）设置一个轻量 `Checkpoint` 项，集中执行全量宿主机单测、`idf.py build`（核对固件体积/分区余量）与该阶段必要的 Wokwi/真机联调核验。

## 4. 标准 `specs/<ver>/tasks.md` 模板

```markdown
# Implementation Plan: esp32-s3-edge-gateway <Version> (<Theme>)

> **Status**: `Active` | `Completed (Frozen)`
> **Design & Architecture Notes**: [design.md](design.md)
> **Predecessor**: [../<prev>/tasks.md](../<prev>/tasks.md)

## Goals & Traceability Index

- **G1 (<Short Title>)**: <一句话量化或机制目标，注明关联 AGENTS.md 不变量 #N>

---

## Tasks

- [ ] 1. <Milestone / Epic Title> (`M<X>`: `G1`)
  - [ ] 1.1 <动词开头的原子子任务标题>
    - Meta: `Track: R | Redlines: #2, #6 | Verify: full | Depends on: none`
    - Files: `components/.../foo.c`, `components/.../foo.h`, `tests/test_foo.py` (sync: `ai-workflow/STATES.md`)
    - Spec:
      - <核心机制、契约边界与兼容性要求 1>
      - <核心机制、契约边界与兼容性要求 2>
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `idf.py build` 零新增警告
    - Hardware/Sim Gate: <无则省略；有则写明 Wokwi/MQTTX/真机实测步骤与归口验证节点>

  - [ ] 1.2 Checkpoint — <里程碑全量构建、单测与 Wokwi/MQTTX 实测收口说明>
```

## 5. 版本切换与完结规范

1. **新建版本计划时**：
   - 创建 `specs/<new_ver>/design.md` 与 `specs/<new_ver>/tasks.md`（顶部标 `Status: Active`）；
   - 将上一完结版本的 `tasks.md` 顶部标为 `Status: Completed (Frozen)`；
   - 更新 `specs/README.md` 中的 `Active Spec` 链接与版本台账表。
2. **执行演进偏离原描述时**：
   - 子任务验收通过并回勾 `[x]` 时，若实测方案相对原 `Spec` 有重要调优演进，可在该任务末尾追加一行 `- Archive: [YYYYMMDD-slug.md](../../docs/changes/YYYYMMDD-slug.md)（简述实测落地口径）`，保持任务清单与工程事实一致。
3. **规范自检**：
   - 每次修改 `specs/` 后运行 `python -m unittest discover -s tests -v`，确保 `test_ai_workflow_sync.py` 校验通过（活跃指针有效且全仓规范文档无控制字符）。
