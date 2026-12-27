# 高风险任务与无 Git 快照补充（按需读取）

触发条件（与 R/N 轨道正交，叠加执行）：**改 Flash 持久化格式/分区布局/NVS 语义**、**改双核并发/看门狗/OTA 回滚逻辑**、**破坏性 MQTT 协议变更**、**改 ≥6 个手写文件**（与 `plan-tasks` 单任务 `≤5` 个手写文件上限衔接），或 **无 Git 项目**。

## 1. 高风险任务（Git 项目）
- **必须建 `task.md`**，状态、`plan_version`、`approved_version` 只记在 `task.md` 元信息中（不另建 `status.json`）。每次闸门 1 方案变更 `plan_version` +1；开发者批准后令 `approved_version = plan_version`，二者相等方可进入 Step 5。
- **基线与交付一律 full**：同时执行宿主机单测（`python -m unittest discover -s tests -v`）与固件构建（`idf.py build`），并在 `.ai-tasks/<id>/task.md` 记录基线与交付结果摘要。
- **快照**：目标文件开始前不干净 → 必须有 `pre_task.patch` + `git stash create` SHA（见 CORE Step 2.6）；干净 → `HEAD` 即还原点，不做副本与手工 SHA-256。
- **Flash 持久化 / OTA 类改动额外验收**：说明旧分区数据（`cache`/`syslog`/NVS）或旧固件在升级/回滚后的兼容行为（自动迁移 / 兼容读取 / 校验跳过），涉及 `edge_cache` 时至少有 1 条宿主机单测覆盖边界或历史数据兼容。

## 2. 测试命令一致性
基线与交付使用 `AGENTS.md` 中的同一命令集（运行器、参数、cwd 固定为项目根）。宿主机 `unittest` 选择集可以是基线的超集（新增用例列明），不得缩小；构建命令必须逐条一致，否则判 `UNKNOWN`。

## 3. 无 Git 项目快照（本仓库不适用，保留以备移植；优先建议 `git init`）
- 目标文件副本放 `.ai-tasks/<task_id>/baseline/files/<相对路径>`；排除 `build/`、`managed_components/`、构建输出、>50MB 二进制、敏感文件（只记路径与哈希）。
- `baseline/manifest.json`：
  ```json
  {"task_id":"…","files":[{"path":"main/app_main.c","exists":true,"sha256_pre":"…","sha256_ai_edit":"…","copy":true},
                          {"path":"components/new.c","exists":false,"sha256_pre":null,"sha256_ai_edit":"…"}]}
  ```
- 每写完一个目标文件更新 `sha256_ai_edit`；新增文件记 `exists:false`，回滚时按记录删除。

## 4. 清理
任务 `complete` 后由开发者确认清理 `.ai-tasks/<id>/`；AI 不得自动递归删除任务目录。
