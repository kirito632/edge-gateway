# 高风险任务与无 Git 快照补充（按需读取）

触发条件：**高风险任务**（触红线 / 改 ≥5 个文件 / 改持久化或并发）或 **无 Git 项目**。

## 1. 快照与清单（仅确实无法使用 Git 时执行；优先建议 `git init`）
- 目标文件副本放 `.ai-tasks/<task_id>/baseline/files/<相对路径>`。
- 排除（只记路径与哈希，不复制）：依赖目录、构建输出、数据库、缓存、>50MB 二进制、敏感文件。
- `baseline/manifest.json`：
  ```json
  {"task_id":"…","files":[{"path":"src/a.py","exists":true,"sha256_pre":"…","sha256_ai_edit":"…","copy":true},
                          {"path":"src/new.py","exists":false,"sha256_pre":null,"sha256_ai_edit":"…"}],
   "test_config":[{"path":"pytest.ini","sha256":"…"}],"sensitive":[{"path":".env","sha256":"…","copy":false}]}
  ```
- 每写完一个目标文件更新 `sha256_ai_edit`；新增文件记 `exists:false`，回滚时按记录删除。

## 2. 状态文件 `status.json`（跨会话高风险事实源）
仅跨会话或高风险留档任务维护：
`{"task_id","status","plan_version","approved_version","touched_files":[],"baseline":"done|unknown","next_action","updated_at"}`；每次闸门 1 方案变更递增 `plan_version`，开发者批准后置 `approved_version = plan_version`，二者相等方可进入交付。

## 3. 测试命令一致性
基线与交付记录同一命令（运行器、参数、cwd、测试配置、关键环境变量）；选择集可以是基线的超集（新增用例列明），不得缩小。跨模块/高风险最终交付必须跑 `full_suite_command`（若已配置）。

## 4. 交付产物与清理
- 高风险任务在 `.ai-tasks/<task_id>/delivery/` 保存重跑结果与 `case_diff.md`（按用例 ID 对照基线与交付）。
- 任务 `complete` 后由开发者确认清理 `baseline/files/`；AI 不得自动递归删除任务目录。
