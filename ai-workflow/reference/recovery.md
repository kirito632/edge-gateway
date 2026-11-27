# 熔断与回滚（按需读取）

## 双败熔断
- 一次尝试 = 针对某个根因假设的完整修改 + 验证闭环；TDD 红阶段、环境错误（如受限沙箱 `WinError 623`）、已验证 flaky 不计入。
- 触发任一即熔断：**同一假设连续 2 次失败或引入回归**；**本任务累计 4 次失败尝试**（不论假设是否相同）。
- 熔断步骤：
  1. 保存 AI-only 补丁 `.ai-tasks/<id>/patches/attempt_<N>.patch`（见下方“补丁口径”；直通任务未建目录时临时创建 `<YYYYMMDD-slug>`）；
  2. 按回滚规程恢复，重跑基线（同范围）确认与原基线一致；
  3. 输出《假设推翻备忘》（推翻了哪些前提、新的候选根因）；
  4. 回到 Step 2 重新调查并重新进入闸门 1。
- 单任务最多 2 次熔断，之后停止 AI 尝试，转开发者接管。

## 补丁口径
- 目标文件开始前**干净**：`git diff -- <files>` 即 AI-only 补丁；新增文件用 `git diff --no-index NUL <file>`（PowerShell）或整文件归档。
- 目标文件开始前**已脏**：AI-only 补丁 = 当前 diff 相对 `pre_task.patch` 的增量。生成方式：`git diff <stash_create_sha> -- <files>`（`git stash create` 记录的 SHA 即任务开始时的工作区状态）。

## 回滚规程
1. **归档补丁**（见上）。
2. **确认未混入外部修改**：用 `git diff <stash_create_sha 或 HEAD> -- <files>` 逐文件确认差异只来自 AI；有无法解释的差异 → **禁止自动恢复**，输出差异交开发者。
3. **逐文件恢复**：
   - 开始前干净的文件：`git restore -- <file>`；
   - 开始前已脏的文件：**禁止 `git restore`**，用 `git apply -R .ai-tasks/<id>/patches/attempt_<N>.patch` 反向应用 AI 补丁；反向应用失败 → 停止并交开发者；
   - 任务中新建的文件：逐个删除；敏感文件由开发者手动恢复。
4. **禁止全仓库命令**：`git restore .`、`git checkout -- .`、`git reset --hard`、`git clean -fd`、`git stash`/`git stash pop`、递归删除项目根。
5. **校验**：重跑基线结果须与原基线一致，脏文件的 `git diff -- <file>` 须与 `pre_task.patch` 一致；不一致或暂存区被意外改动时停止并转人工。
6. 有 `task.md` 时记录回滚原因与补丁路径并将状态置 `blocked`。
