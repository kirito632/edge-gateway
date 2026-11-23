# 复杂状态机参考设计示例 (STATES_EXAMPLE.md)

> ⚠️ **声明**：本文件为工程模式参考示范（涵盖并发防抖、请求取消、现场暂存与幂等性重放机制），供复杂业务模块参考，并非所有新项目的通用硬性约束。实际项目的真实契约请在 `ai-workflow/STATES.md` 中维护。

---

## 示例一：用户认证与会话 (Auth)
- **状态所有者 (Owner)**: `src/services/auth_service` (单例管理)
- **状态集合 (States)**:
  - `IDLE_ANONYMOUS` (未登录/游客态)
  - `LOGGING_IN` (正在验证登录凭证)
  - `AUTHENTICATED` (认证完成，持有有效 Token)
  - `TOKEN_REFRESHING` (Token 过期，正在执行并发互斥的静默刷新)
- **并发与防重机制 (Concurrency)**:
  - 在 `LOGGING_IN` 状态下，前端需禁用提交按钮防重，服务端需提供幂等防重保障。
  - **并发 401 队列重放原则**：
    - 仅允许第一个遇到 401 的请求触发刷新，其余并发请求进入等待队列。
    - ⚠️ **幂等性检查（强制）**：只有满足**幂等性**的只读请求（GET）或带有唯一幂等键（Idempotency Key）的写入请求才允许在刷新成功后自动重放；**非幂等写入操作（如未带幂等键的扣款、提交表单）严禁静默重放**，必须抛出错误并提示用户确认重试。
- **暂存与恢复机制 (Recovery)**:
  - 遇到 401 需重新登录时，记录当前的导航路径 `auth_redirect_target`；登录成功后重定向还原现场。
- **跃迁规则 (Transitions)**:
  - `IDLE_ANONYMOUS` + [提交登录] -> `LOGGING_IN`
  - `LOGGING_IN` + [成功] -> `AUTHENTICATED` (持久化 Token 并分发 AuthChanged 事件)
  - `LOGGING_IN` + [凭证错误] -> 回退到 `IDLE_ANONYMOUS` (错误码: `ERR_AUTH_INVALID_CREDENTIALS`)
  - `AUTHENTICATED` + [401且触发静默刷新] -> `TOKEN_REFRESHING`
  - `TOKEN_REFRESHING` + [刷新成功] -> 回到 `AUTHENTICATED` 并按幂等规则重放请求
  - `TOKEN_REFRESHING` + [刷新失败/过期] -> `IDLE_ANONYMOUS` (错误码: `ERR_AUTH_REFRESH_EXPIRED`，弹出重新登录提示)
- **错误码与映射**:
  - `ERR_AUTH_INVALID_CREDENTIALS`: 用户名或密码错误。表现：表单高亮提示，清空密码框。
  - `ERR_AUTH_REFRESH_EXPIRED`: 刷新凭证过期。表现：清理本地无效凭证，Toast 提示“登录已过期，请重新登录”，跳转登录页。

---

## 示例二：数据加载与网络通信 (DataSync)
- **状态所有者 (Owner)**: 各页面/数据 Hook 或 ViewModel
- **状态集合 (States)**:
  - `DATA_UNLOADED` (初始化完成，尚未发起请求)
  - `DATA_FETCHING` (请求进行中，展示骨架屏或 Loading 指示器)
  - `DATA_READY` (请求成功，数据解析完成并成功渲染)
  - `DATA_EMPTY` (请求成功但结果为空集，展示缺省空状态)
  - `DATA_ERROR` (请求失败，展示重试界面或保留旧视图)
- **并发与取消机制 (Cancellation)**:
  - ⚠️ **业务取消语义检查**：
    - 当且仅当当前请求与前序请求**存在明确覆盖替代关系（例如同一搜索框的连续输入防抖）**时，才允许通过 `AbortController.abort()` 取消前序未决请求。
    - 若前序请求属于合法的独立并行查询（例如多个并行图表数据拉取），**严禁无脑 abort**。
- **跃迁规则 (Transitions)**:
  - `DATA_UNLOADED` / `DATA_READY` / `DATA_ERROR` + [发起加载] -> `DATA_FETCHING`
  - `DATA_FETCHING` + [返回数据且 length > 0] -> `DATA_READY`
  - `DATA_FETCHING` + [返回数据且 length == 0] -> `DATA_EMPTY`
  - `DATA_FETCHING` + [网络超时/5xx] -> `DATA_ERROR` (错误码: `ERR_DATA_FETCH_TIMEOUT` 或 `ERR_DATA_SERVER_5XX`)
- **错误码与映射**:
  - `ERR_DATA_FETCH_TIMEOUT`: 网络超时。若之前为 `DATA_READY`，保留已有视图并触发弱 Toast 提示；若初次加载失败，展示居中全屏错误卡片及“重试”按钮。
  - `ERR_DATA_SCHEMA_MISMATCH`: 数据解析异常。上报前端异常日志，页面展示友好错误，严禁抛出未捕获异常导致页面白屏。
