# Implementation Plan: esp32-s3-edge-gateway v1.1 (Reliability, Throughput & Security Hardening)

> **Status**: `Completed (Frozen)`
> **Design & Architecture Notes**: [design.md](design.md)
> **Predecessor**: [../v1.0/tasks.md](../v1.0/tasks.md)

## Goals & Traceability Index

- **G1 (Host-Compiled C Verification & CI)**: 建立零外网依赖的宿主机 C 源码编译单测（直接执行真实 `edge_storage.c` / `modbus_rtu.c`）与自动化构建检查，消除 Python 重写模型与真实固件脱节风险（关联 `AGENTS.md` 不变量 #2, #6）。
- **G2 (Dual-Core Bus Concurrency & RS485 Determinism)**: 修复双核并发访问同一 Modbus UART 的帧交错竞态，补齐 RS485 半双工方向控制、异常帧识别与采样绝对周期抗漂移，闭合 Wi-Fi 断连 PUBACK 唤醒与落盘错误告警（关联不变量 #1, #4, #6）。
- **G3 (Power-Loss Atomic Storage & Non-Blocking Syslog)**: 实现 NOR Flash 缓存两阶段提交写入与坏槽位持久化作废，修复 `syslog` 满环扇区边界冷启动恢复盲点，并将日志落盘异步化以降低 Flash 互斥锁占用（关联不变量 #1, #2, #3）。
- **G4 (High-Throughput Backfill & Compact Storage)**: 支持离线补传批量打包与单次 PUBACK 批量确认、紧凑二进制缓存记录（兼容排空历史 v2 数据）及扇区头索引加速冷启动扫描，提升补传吞吐并降低 Flash 磨损（关联不变量 #2, #3, #4）。
- **G5 (Authenticated Control Plane & End-to-End OTA Safety)**: 提供生产级 TLS + 下行指令 HMAC 防重放鉴权、固件签名校验与防降级策略，并将 OTA 自检升级为端到端 MQTT 业务连通确认，同时保持开发态 Wokwi 开箱即用（关联不变量 #4, #5, #6）。
- **G6 (Low-Overhead UI & Crash Observability)**: 将 LVGL 界面刷新改为脏检查按需重绘与按键中断消抖，补齐 `coredump` 分区与任务栈水位/堆低水位/复位原因遥测诊断能力（关联不变量 #1, #6）。

---

## Tasks

- [x] 1. 宿主机 C 源码单测基础设施与自动化门禁 (`M1`: `G1`)
  - [x] 1.1 搭建 `edge_storage` 与 `modbus_rtu` 宿主机 C 源码编译测试桩 ([design.md §2.1, §3](design.md))
    - Meta: `Track: N | Redlines: none | Verify: smoke | Depends on: none`
    - Files: `tests/host_c/esp_idf_shim.h`, `tests/host_c/esp_idf_shim.c`, `tests/host_c/test_host_runner.c`, `tests/test_c_host_suite.py`
    - Spec:
      - 提供内存模拟 NOR Flash（严格实施 `1 -> 0` 位编程约束与按扇区擦除为 `0xFF`）、FreeRTOS 互斥锁与 NVS 轻量级桩，直接编译原样 `components/edge_storage/edge_storage.c` 与 `components/modbus_rtu/modbus_rtu.c`（CRC16 纯函数），零固件源码入侵。
      - 通过 `tests/test_c_host_suite.py` 自动探测宿主机 C 编译器（未安装时明确报错或按环境约定提示，禁止静默吞错），纳入 `python -m unittest discover -s tests -v` 统一执行，覆盖现有环形回绕、位清零确认与 CRC16 基准向量。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿

  - [x] 1.2 增加 GitHub Actions 离线单测与双配置固件构建工作流 ([design.md §2.1](design.md))
    - Meta: `Track: R | Redlines: #5 | Verify: smoke | Depends on: 1.1`
    - Files: `.github/workflows/ci.yml`
    - Spec:
      - 在 CI 中串行执行宿主机 `python -m unittest discover -s tests -v` 与基于 ESP-IDF v5.4 容器的 `idf.py build`，开启编译警告检查并输出分区余量摘要。
      - 不引入外部付费或需真实硬件在线的阻塞步骤，确保 PR / Push 均可零外网业务依赖跑通。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + 本地 YAML 语法与步骤路径核验通过

  - [x] 1.3 Checkpoint — M1 宿主机 C 测试基线收口
    - Meta: `Track: N | Redlines: none | Verify: full | Depends on: 1.1, 1.2`
    - Files: none
    - Spec:
      - 集中运行宿主机 Python + C 编译单测套件与 `idf.py build`，记录当前固件体积、启动扫描与缓存模型初始基线。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `idf.py build` 零新增警告

- [x] 2. 双核总线并发安全、RS485 半双工与确定性采样加固 (`M2`: `G2`)
  - [x] 2.1 修复双核 Modbus UART 并发竞态并补齐 RS485 方向控制与异常帧解析 ([design.md §2.2, §3](design.md))
    - Meta: `Track: R | Redlines: #5, #6 | Verify: full | Depends on: 1.3`
    - Files: `components/modbus_rtu/include/modbus_rtu.h`, `components/modbus_rtu/modbus_rtu.c`, `main/Kconfig.projbuild`, `main/app_main.c`, `tests/test_modbus_protocol.py` (sync: `ai-workflow/STATES.md`, `sdkconfig.defaults`, `diagram.json`)
    - Spec:
      - 在 `modbus_rtu` 内部引入总线互斥锁保护完整「清缓冲 → 发送 → 等待发送完成 → 接收校验」半双工事务，消除 Core 1 `sensor_poll_task` 与 Core 0 `set_relay` / `factory_reset` 并发访问同一 UART 的帧交错竞态，且阻塞超时受控不饿死 TWDT。
      - 新增 Kconfig `CONFIG_GATEWAY_RS485_DE_PIN`（默认 `-1` 保持现有 Wokwi 引脚兼容；`>= 0` 时启用 `UART_MODE_RS485_HALF_DUPLEX` 并绑定 RTS 引脚），核对 `diagram.json` 与 `sdkconfig.defaults` 对齐。
      - 读寄存器路径改为先读 3 字节帧头区分正常响应与 5 字节异常响应（`func | 0x80`），立即返回明确错误码而非空等整包超时。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `idf.py build` 零新增警告
    - Hardware/Sim Gate: 在 2.3 Checkpoint 验证 Wokwi 模拟模式回归及 `set_relay` 高频并发压测；真机 MAX485 收发方向切换按需实测

  - [x] 2.2 消除采样周期累积漂移并修复断网 PUBACK 唤醒与落盘吞错 ([design.md §2.2](design.md))
    - Meta: `Track: R | Redlines: #6 | Verify: full | Depends on: 2.1`
    - Files: `main/app_main.c`, `components/net_mqtt/net_mqtt.c` (sync: `ai-workflow/STATES.md`)
    - Spec:
      - `sensor_poll_task` 改用绝对唤醒时刻推进采样节拍，等待过程保持 `<= 500ms` 分片喂狗并即时响应 `s_poll_interval_ms` 动态调小，消除轮询耗时造成的周期正向漂移。
      - `net_mqtt.c` 在 `WIFI_EVENT_STA_DISCONNECTED` 分支同步调用 `abort_pending_puback(ESP_ERR_INVALID_STATE)`，避免 Wi-Fi 先断时 QoS1 发布空等超时。
      - 检查在线直发失败回退 `edge_cache_push()` 的返回值，失败时记录 `GW_LOG_ERROR` 并计入丢弃统计，严禁静默吞错。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `idf.py build` 零新增警告
    - Hardware/Sim Gate: 在 2.3 Checkpoint 通过 Wokwi 模拟断网按键与采样时间戳序列验证唤醒延迟与周期稳定性

  - [x] 2.3 Checkpoint — M2 并发、采样节拍与断网恢复联调收口
    - Meta: `Track: N | Redlines: none | Verify: full | Depends on: 2.1, 2.2`
    - Files: none
    - Spec:
      - 全量运行单测与固件编译，并在 Wokwi + MQTTX 下联调采样周期抖动对比、模拟断网瞬时唤醒以及 `set_relay` 与轮询并发执行无异常。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `idf.py build` 零新增警告
    - Hardware/Sim Gate: Wokwi 仿真 + MQTTX 连续下发 `set_relay` / `set_interval` 并切换 `[N]` 断网键，无 TWDT 复位或帧错乱

- [x] 3. NOR Flash 掉电原子提交、Syslog 恢复修复与异步日志落盘 (`M3`: `G3`)
  - [x] 3.1 实现 `edge_cache` 两阶段掉电原子写入与坏槽位持久化作废 ([design.md §2.3, §4](design.md))
    - Meta: `Track: R | Redlines: #2, #6 | Verify: full | Depends on: 1.3`
    - Files: `components/edge_storage/edge_storage.c`, `components/edge_storage/include/edge_storage.h`, `tests/host_c/test_host_runner.c`, `tests/test_cache_ring_recovery.py` (sync: `ai-workflow/STATES.md`)
    - Spec:
      - `edge_cache_push()` 改为两阶段写入：阶段 1 写入除 `magic` 外的元数据与有效载荷（`magic` 保持 `0xFFFFFFFF`），阶段 2 单独写入 `CACHE_MAGIC_VALID` 作为原子提交点。
      - 冷启动扫描与扇区中途脏槽检测改为校验整个槽位是否全 `0xFF`（防止半写未提交槽位被二次覆写导致 NOR 位冲突），并在扫描期校验有效槽位的 CRC。
      - `edge_cache_peek()` 遇到长度越界或 CRC 损坏槽位时，在 Flash 上执行 `1 -> 0` 位清零标记为已作废并累加诊断计数，避免每次重启重复计入 `pending_count`；`edge_cache_ack()` 写失败时记录明确错误日志。
      - 在宿主机 C 单测中对单条写入全字节偏移范围做掉电中断故障注入，断言恢复后已确认数据不重发、已提交数据零丢失、`pending_count` 与实际可读条数严格一致。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `idf.py build` 零新增警告

  - [x] 3.2 重构 `syslog` 条目序号结构以根治满环扇区边界冷启动恢复盲点 ([design.md §2.3, §3](design.md))
    - Meta: `Track: R | Redlines: #2 | Verify: full | Depends on: 3.1`
    - Files: `components/edge_storage/edge_storage.c`, `components/edge_storage/include/edge_storage.h`, `tests/host_c/test_host_runner.c` (sync: `ai-workflow/STATES.md`)
    - Spec:
      - 升级 `syslog` 槽位头部魔数并引入单调递增日志序号与截断 `boot_id`（保持固定槽位尺寸整除 4KB 扇区），旧版无序号日志在冷启动扫描时安全忽略并在后续擦写中自然回收。
      - 冷启动按全局最大有效序号定位 `s_log_write_off` 与回绕状态，彻底消除「写满回绕且恰好停在扇区边界无 `0xFFFF` 空槽」时误重置到偏移 0 覆盖最新日志的缺陷。
      - 宿主机 C 单测覆盖未满环、跨扇区满环回绕、恰好停在扇区首地址掉电及跨多次重启倒序分页读取用例。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `idf.py build` 零新增警告

  - [x] 3.3 将 `syslog` 落盘改为异步后台队列并解耦 NVS 锁争用 ([design.md §2.3, §4](design.md))
    - Meta: `Track: R | Redlines: #6 | Verify: full | Depends on: 3.2`
    - Files: `components/edge_storage/edge_storage.c`, `components/edge_storage/include/edge_storage.h`, `main/app_main.c`, `components/edge_ota/edge_ota.c` (sync: `ai-workflow/STATES.md`)
    - Spec:
      - `edge_syslog_write()` 改为非阻塞入有界队列（队满按策略丢弃并计数，绝不阻塞 Wi-Fi/MQTT 事件回调、传感器轮询或 LVGL 任务），由固定在 Core 0 的低优先级后台任务批量落盘并接入喂狗或受控休眠。
      - 新增带超时 `edge_syslog_flush(timeout_ms)`，在受控重启、OTA 切换重启与回滚重启前调用以确保关键尾日志落盘。
      - 将 `edge_config_*` NVS 读写从 `s_flash_mutex` 解耦（使用独立配置互斥锁或依赖 NVS 内部锁，严守不变量 #3 值变化才 `nvs_commit()`）。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `idf.py build` 零新增警告
    - Hardware/Sim Gate: 在 3.4 Checkpoint 验证日志高频写入期间 LVGL 翻页响应及远程 `reboot` / `rollback` 尾日志留存

  - [x] 3.4 Checkpoint — M3 掉电一致性与异步日志实测收口
    - Meta: `Track: N | Redlines: none | Verify: full | Depends on: 3.1, 3.2, 3.3`
    - Files: none
    - Spec:
      - 全量通过宿主机掉电注入单测与固件编译，在 Wokwi 中验证断网积压、日志分页倒序浏览及重启后缓存/日志恢复完整性。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `idf.py build` 零新增警告
    - Hardware/Sim Gate: Wokwi 仿真触发断网缓存、切换 `[P]`/`[U]`/`[D]` 查看 Syslog 并执行重启恢复验证

- [x] 4. 紧凑缓存 v3、冷启动加速与高吞吐批量补传 (`M4`: `G4`)
  - [x] 4.1 引入紧凑二进制缓存格式 v3、扇区头索引加速扫描与 v2 无损排空兼容 ([design.md §2.4, §3, §4](design.md))
    - Meta: `Track: R | Redlines: #2, #6 | Verify: full | Depends on: 3.4`
    - Files: `components/edge_storage/include/edge_storage.h`, `components/edge_storage/edge_storage.c`, `tests/host_c/test_host_runner.c` (sync: `ai-workflow/STATES.md`)
    - Spec:
      - 新增结构化二进制遥测缓存 API 与紧凑槽位布局 v3（槽位大小为 2 的幂且整除扇区，保留两阶段提交与 `1 -> 0` 位清零确认），携带设备在线质量位掩码，消除 JSON 文本长度逼近上限风险并成倍提升单分区可缓存条数、降低同数据量下的扇区擦除次数。
      - 利用扇区首槽位/扇区头单调序号索引优化 `scan_cache_partition()`，将常规冷启动从全分区逐槽细扫收敛为「扇区头扫描 + 活跃扇区细扫」，记录优化前后扫描读取字节数与耗时对比。
      - 升级兼容与防回滚保护：冷启动若检测到未排空的 v2 待传槽位，或当前固件处于 OTA `PENDING_VERIFY` 状态，继续以 v2 兼容模式排空/追加，待 v2 排空且固件已确认有效后再在扇区边界切换至 v3。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `idf.py build` 零新增警告

  - [x] 4.2 实现批量 Peek/Ack 接口、历史通道批量补传与实时通道非阻塞入队 ([design.md §2.4, §3, §4](design.md))
    - Meta: `Track: R | Redlines: #1, #5, #6 | Verify: full | Depends on: 4.1`
    - Files: `components/edge_storage/include/edge_storage.h`, `components/edge_storage/edge_storage.c`, `components/net_mqtt/net_mqtt.c`, `main/Kconfig.projbuild`, `main/app_main.c` (sync: `ai-workflow/STATES.md`, `sdkconfig.defaults`, `tests/test_dual_channel_payload.py`)
    - Spec:
      - `edge_storage` 新增按 FIFO 顺序批量读取 `edge_cache_peek_batch()` 与批量位清零确认 `edge_cache_ack_n()`。
      - 新增 Kconfig 批量补传上限配置（设为 `1` 时保持原有单对象 JSON 契约完全兼容；`> 1` 时将多条缓存打包为单次 QoS1 发布，仅在收到 Broker PUBACK 后一次性确认对应条数，严格保持 At-Least-Once 与 FIFO 顺序），并在遥测 JSON 中附带向后兼容的传感器在线质量字段。
      - `net_mqtt_publish_qos0()` 改用非阻塞入队接口避免网络拥塞拖慢 `mqtt_live_task`。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `idf.py build` 零新增警告
    - Hardware/Sim Gate: 在 4.3 Checkpoint 实测断网积压恢复后的补传吞吐（条/秒）与清空耗时对比

  - [x] 4.3 Checkpoint — M4 补传吞吐、Flash 擦写与冷启动耗时基准收口
    - Meta: `Track: N | Redlines: none | Verify: full | Depends on: 4.1, 4.2`
    - Files: none
    - Spec:
      - 汇总宿主机与 Wokwi/MQTTX 实测对比指标（单分区容量、同样本量擦除次数、冷启动扫描耗时、积压补传吞吐），确保无 TWDT 超时或序号乱序。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `idf.py build` 零新增警告
    - Hardware/Sim Gate: Wokwi + MQTTX 断网积压后恢复联网，核对历史主题 `(boot, seq)` 连续无丢且吞吐较停等基线显著提升

- [x] 5. 远程控制面鉴权、TLS 配置分层与端到端 OTA 安全闭环 (`M5`: `G5`)
  - [x] 5.1 接入 SNTP 时间同步并实现下行指令 HMAC-SHA256 防重放鉴权 ([design.md §2.5, §3](design.md))
    - Meta: `Track: R | Redlines: #1, #3, #4, #5, #6 | Verify: full | Depends on: 2.3`
    - Files: `components/net_mqtt/include/net_mqtt.h`, `components/net_mqtt/net_mqtt.c`, `main/Kconfig.projbuild`, `main/app_main.c`, `tests/test_cmd_auth.py` (sync: `ai-workflow/STATES.md`, `ai-workflow/MEMORY.md`)
    - Spec:
      - 联网获 IP 后按配置启动非阻塞 SNTP 对时；遥测与鉴权逻辑支持判断系统纪元时间是否已同步（未同步时平稳退化使用单调运行时间）。
      - 基于 mbedTLS 原生 HMAC-SHA256 校验下行指令签名、时间窗与最近请求防重放缓存；鉴权密钥从独立只读/受保护 NVS 命名空间加载，**严禁在源码或默认配置中硬编码生产密钥**。
      - 通过 Kconfig 控制开发态免签兼容模式（保持现有 Wokwi / MQTTX 调试开箱可用）与强制验签模式；验签失败统一回执明确错误码并记入 `syslog`，日志禁止打印敏感摘要原文或密钥。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `idf.py build` 零新增警告
    - Hardware/Sim Gate: 在 5.3 Checkpoint 用 MQTTX 验证合法签名放行、篡改参数拒绝与重放指令拦截

  - [x] 5.2 补齐 MQTTS 支持、OTA 端到端业务自检、防降级校验与生产安全叠加配置 ([design.md §2.5, §3, §4](design.md))
    - Meta: `Track: R | Redlines: #3, #4, #5, #6 | Verify: full | Depends on: 5.1`
    - Files: `components/net_mqtt/net_mqtt.c`, `components/edge_ota/edge_ota.c`, `main/app_main.c`, `sdkconfig.defaults.prod`, `.github/workflows/ci.yml` (sync: `ai-workflow/STATES.md`)
    - Spec:
      - `net_mqtt` 识别 `mqtts://` URI 时自动挂载 `esp_crt_bundle_attach` 校验服务端证书。
      - `edge_ota_start_async()` 在当前分区处于 `PENDING_VERIFY` 时提前拦截并返回明确状态码（回执 `"pending_verify"`）；解析新镜像头时对比版本号，默认拒绝低于当前版本的降级刷写（显式 `force=true` 且通过鉴权时除外）。
      - `check_ota_self_test()` 在原有双核心跳与 Wi-Fi 连通基础上，要求 MQTT 已连接且至少完成一次 Broker 交互确认后才调用 `edge_ota_confirm_valid()`，真正闭环业务链路防变砖自检。
      - 新增生产配置叠加层 `sdkconfig.defaults.prod`（关闭明文 HTTP OTA、强制指令验签、启用本地镜像签名校验选项说明），并在 CI 中增加生产配置构建验证（构建期使用临时生成的测试签名密钥，私钥不入库）。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + 默认配置与 `sdkconfig.defaults.prod` 叠加配置 `idf.py build` 均零新增警告
    - Hardware/Sim Gate: 在 5.3 Checkpoint 演练 MQTTS 连接、`PENDING_VERIFY` 期间二次 OTA 拦截及端到端自检确认/超时回滚

  - [x] 5.3 Checkpoint — M5 控制面安全与双配置 OTA 演练收口
    - Meta: `Track: N | Redlines: none | Verify: full | Depends on: 5.1, 5.2`
    - Files: none
    - Spec:
      - 验证默认开发配置与生产安全叠加配置均可独立干净构建，完成指令鉴权与 OTA 自检/回滚链路联调。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + 双配置 `idf.py build` 零新增警告
    - Hardware/Sim Gate: Wokwi / MQTTX 完成签名指令验证、OTA 升级自检确认与断网超时自动回滚演练

- [x] 6. LVGL 按需重绘优化与现场崩溃可观测性 (`M6`: `G6`)
  - [x] 6.1 实现 LVGL 控件脏检查按需刷新与 GPIO 按键中断消抖 ([design.md §2.6](design.md))
    - Meta: `Track: R | Redlines: #5, #6 | Verify: full | Depends on: 2.3`
    - Files: `components/gateway_ui/gateway_ui.c`, `main/Kconfig.projbuild` (sync: `sdkconfig.defaults`)
    - Spec:
      - 缓存上一帧已渲染的数值、网络状态徽章、缓存计数与休眠倒计时秒数，仅当对应字段实际变化时才调用 `lv_label_set_text` / `lv_bar_set_value`，避免每 500ms 全屏控件无效重绘与无谓 SPI 传输。
      - 将 4 颗物理按键（`NET=4, PAGE=5, UP=6, DN=7`）从纯 50ms 轮询升级为 GPIO 边沿触发通知 + 软件消抖窗口（ISR 仅做最小队列/任务通知唤醒，不执行耗时或 Flash 操作），保持原有页面切换与 10s 空闲息屏交互语义不变。
      - 支持在 Kconfig 中配置 SPI 像素时钟与双缓冲开关，确保无 PSRAM 时内部 DMA RAM 分配依然安全降级（守住不变量 #6）。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `idf.py build` 零新增警告
    - Hardware/Sim Gate: 在 6.3 Checkpoint 验证 Wokwi ILI9341 显示、四键消抖响应及 10s 息屏唤醒

  - [x] 6.2 追加 Flash `coredump` 分区并扩展运行时栈/堆水位与复位原因诊断 ([design.md §2.6, §4](design.md))
    - Meta: `Track: R | Redlines: #1, #2, #5 | Verify: full | Depends on: 3.4`
    - Files: `partitions.csv`, `sdkconfig.defaults`, `main/app_main.c` (sync: `ai-workflow/STATES.md`)
    - Spec:
      - 在 `partitions.csv` 尾部空闲区域（`0x720000` 之后，严格不动 `ota_0`、`ota_1`、`cache`、`syslog` 既有偏移与大小）新增 `coredump` 分区并开启 `CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH=y`；若经 OTA 升级的旧分区表不含该分区，启动仅告警不崩溃。
      - 启动时记录 `esp_reset_reason()` 写入 `syslog`；在 `get_status` 下行回执中向后兼容地新增复位原因、最小剩余堆（`esp_get_minimum_free_heap_size()`）以及各核心常驻任务的栈高水位字节数，便于量化校准各任务栈配额。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + `idf.py build` 零新增警告
    - Hardware/Sim Gate: 在 6.3 Checkpoint 通过 MQTTX 下发 `get_status` 核对新增健康诊断字段与各任务实测栈余量

  - [x] 6.3 Checkpoint — v1.1 全量回归、性能对比汇总与里程碑收口
    - Meta: `Track: N | Redlines: none | Verify: full | Depends on: 4.3, 5.3, 6.1, 6.2`
    - Files: none
    - Spec:
      - 执行宿主机全量单测、默认/生产双配置构建、分区余量与任务栈水位审计，完成 Wokwi + MQTTX 端到端回归，冻结 `v1.1` 里程碑。
    - Offline Gate: `python -m unittest discover -s tests -v` 全绿 + 双配置 `idf.py build` 零新增警告
    - Hardware/Sim Gate: Wokwi + MQTTX 全链路联调（实时/历史双通道、断网批量补传、签名指令、OTA 自检回滚、LVGL 页面交互与 `get_status` 诊断）全部通过
