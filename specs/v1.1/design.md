# Design & Architecture Notes: esp32-s3-edge-gateway v1.1

> 本文件记录 `v1.1` 里程碑（可靠性、吞吐与安全加固）的问题背景、代码级根因、备选方案取舍（Why Not）与跨模块排雷推演。
> 最终确定的目标态执行清单见 [tasks.md](tasks.md)；规划规范见 [.agents/skills/plan-tasks/SKILL.md](../../.agents/skills/plan-tasks/SKILL.md)。
> 行号引用基于 v1.0 冻结基线代码，实施前须按 `CORE.md` Step 2 重新核对。

## 1. 背景

v1.0 已经实现了双核调度、Flash 环形缓存 v2、QoS1 补传和双 OTA 回滚。全量代码审查发现了几类问题：一部分只有在**真实硬件**上才会暴露（v1.0 默认开启 `CONFIG_GATEWAY_SIMULATE_SENSOR=y`，相关路径没有被覆盖），另一部分属于**掉电与并发边界**，还有一部分是**吞吐与安全**上的欠账。v1.1 只做加固，不新增业务功能。原则如下：

1. 每项改动都必须先记录基线（吞吐、启动耗时、采样抖动、帧率、擦写次数等），改完再测一次，方向性对比数据写入 `docs/changes/` 归档。
2. 验证能力先行：先补齐能直接运行真实 C 代码的宿主机测试，再动存储层。

## 2. 根因分析（按里程碑）

### 2.1 M1 验证基础设施

- `tests/test_cache_ring_recovery.py` 是用 Python 重写的 `EdgeCacheModel`，**不执行 `edge_storage.c`**，模型和 C 实现可能悄悄不一致。
- 仓库里没有 CI，`idf.py build` 和单测全靠本地手工执行。

### 2.2 M2 并发与外设

| 问题 | 根因位置 | 后果 |
|---|---|---|
| UART 被两个核同时访问 | `modbus_read_registers()`（Core 1 `sensor_poll`）与 `modbus_write_single_register()`（Core 0 `mqtt_upload` 执行 `set_relay` / `factory_reset`）共用 `s_uart_num`，没有互斥 | 帧交错，`uart_flush_input` 冲掉对方的应答，CRC 失败或解析出错误数据 |
| RS485 没有方向控制 | `uart_set_pin(..., UART_PIN_NO_CHANGE, ...)`，也没有调用 `uart_set_mode` | 用 MAX485 一类收发器时发不出数据或收不到应答 |
| 异常帧读不到 | 读路径固定等待 `expected_len` 字节 | 从站回 5 字节异常帧时要白等超时，异常码丢失 |
| 采样周期漂移 | `sensor_poll_task` 在轮询完成**之后**再休眠 `s_poll_interval_ms` | 实际周期 = 轮询耗时 + 间隔，真实 Modbus 超时会让周期明显拉长 |
| PUBACK 等待没有被及时唤醒 | `WIFI_EVENT_STA_DISCONNECTED` 分支没有调用 `abort_pending_puback()` | 正在等待的 QoS1 发布要等满 `PUBACK_TIMEOUT_MS` |
| 错误被吞掉 | 直接发布失败后调用 `edge_cache_push()`，返回值被忽略；`edge_cache_ack()` 写失败时仍然推进指针 | 数据可能静默丢失，或者只会重复却没有任何告警 |

### 2.3 M3 存储一致性

- **写入顺序**：`edge_cache_push()` 把 `magic=VALID` 和 payload 放在同一次 `esp_partition_write` 里，而 magic 位于最前面。如果在写的过程中掉电，会留下「magic 有效、payload 只写了一半」的条目。
- **坏条目不持久作废**：`edge_cache_peek()` 遇到 CRC 或长度错误时，只在 RAM 里推进 `read_off`、递减 `pending`，Flash 上没有改动，所以每次重启都会重新计入。
- **syslog 恢复的盲点**：`scan_syslog_partition()` 靠「第一个已擦除槽位」定位写指针。分区回绕后，如果写指针恰好停在扇区边界（下一个扇区还没擦除），整个分区就找不到 `0xFFFF`，结果 `write_off` 被重置为 0、`s_log_wrapped=false`，会擦掉最新日志。另外条目里没有序号和 boot_id，跨重启的先后顺序无法恢复。
- **同步写日志拖累实时性**：`edge_syslog_write()` 会在 MQTT 事件任务、Wi-Fi 事件循环、UI 任务和传感器任务里被同步调用，每写满一个扇区就要擦除一次，期间一直持有 `s_flash_mutex`。ESP32-S3 擦写 Flash 时会暂停 Cache，没有放进 IRAM 的代码在**两个核**上都会停顿。

### 2.4 M4 补传吞吐与存储效率

- **停等式补传**：每轮最多 5 条，每条都要等 PUBACK，中间还有 10ms 延时，吞吐上限大约是每个 RTT 一条。
- **槽位利用率低**：128B 槽位里存的是 JSON 文本，`ts`、`light`、`seq` 位数变多时会逼近 108B 上限，触发 `ESP_ERR_INVALID_ARG`；二进制记录只需要它的几分之一。
- **冷启动全量扫描**：每次开机都要逐扇区读完 `cache` 和 `syslog` 两个 1MB 分区。
- **离线数据没有质量标记**：`modbus_poll_all()` 在设备离线时仍然输出上一次的数值。
- **实时通道可能阻塞**：`net_mqtt_publish_qos0()` 内部调用 `esp_mqtt_client_publish`，可能阻塞在 socket 写上。

### 2.5 M5 远程控制面与 OTA 安全

- 默认配置是 `mqtt://broker.emqx.io:1883`（明文 + 公共 Broker），`cmd` 主题没有任何鉴权。`ota` 命令可以指定任意 URL，而且 `CONFIG_ESP_HTTPS_OTA_ALLOW_HTTP=y`。也就是说，**任何能连上 Broker 的人都可以远程刷固件、重启设备或恢复出厂设置**。
- OTA 自检只检查任务心跳和 Wi-Fi，没有验证 MQTT 业务链路是否真的可用。
- 设备处于 `PENDING_VERIFY` 时收到 `ota` 命令，会被 `esp_ota_begin` 拒绝，但回执里只有笼统的 `ota_begin_failed`。
- `ts` 是开机时长，重启后无法还原真实时间，下行命令也就无法用时间窗防重放。

### 2.6 M6 UI 与可观测性

- `ui_ctrl_task` 每 500ms 无条件调用所有 `lv_label_set_text` / `lv_bar_set_value`，值没变也会让区域失效并重绘；显示用单缓冲；按键靠 50ms 轮询，没有消抖。
- 没有 coredump 分区，也没有运行时的栈水位、最低堆和复位原因等指标，现场崩溃无法事后分析。

## 3. 方案对比与取舍（Why Not）

| 议题 | 采用 | 不采用及原因 |
|---|---|---|
| Modbus 并发 | 在 `modbus_rtu.c` 内部加总线互斥，覆盖完整的「请求→应答」事务，公共 API 签名不变 | **单主站任务 + 请求队列**：结构更干净，但会把 `set_relay` 改成异步回执，牵动 `app_main` 的命令状态机，爆炸半径大，留到后续版本 |
| RS485 方向 | 使用 IDF 原生 `UART_MODE_RS485_HALF_DUPLEX`，RTS 接 DE/RE，引脚通过 Kconfig 配置，默认 `-1` 表示不启用 | **软件 GPIO 翻转**：时序依赖任务调度，容易丢掉首尾字节 |
| 写入原子性 | 两阶段提交：先写 header 与 payload（magic 保持 `0xFFFFFFFF`），再单独写 magic 作为提交点；判断「脏槽位」时检查**整个槽位**，而不只看 magic | 只靠 CRC 兜底：冷启动计数会偏差，坏条目每次重启都会复现 |
| 坏条目处置 | 复用 `CACHE_MAGIC_SENT` 位清零来作废，另加一个 RAM 计数器做诊断 | 新增 BAD 魔数：扫描逻辑要多一种状态，收益有限 |
| syslog 格式 | 新魔数 + 条目内单调 `seq` + 截断的 boot_id，按最大 seq 恢复写指针。旧格式日志在升级后视为无效（只是诊断数据，可以接受，属于红线 #2，需要批准） | 继续沿用旧格式：恢复的盲点无法根治 |
| 日志异步化 | `edge_syslog_write()` 改为非阻塞入队，由 Core 0 上的低优先级 logger 任务批量落盘；重启或回滚前调用带超时的 flush | RAM 环形缓冲 + 定时刷写：崩溃时丢失的窗口更大，而且仍需要 flush 语义 |
| 缓存 v3 | 二进制记录 + 更小的槽位（2 的幂，整除扇区大小）+ 扇区头记录首个 seq，冷启动先读扇区头，只细扫最新扇区 | **原地把 v2 转成 v3**：掉电中断时风险极高 |
| v2→v3 迁移 | 开机检测到 v2 待传数据时，本次启动继续按 v2 几何结构运行直到排空，然后在扇区擦除边界切换到 v3（跨格式升级依然 At-Least-Once） | 一次性擦除：违反不变量 #4 的不丢语义 |
| 补传加速 | **批量**：一条消息装 N 条记录，收到一次 PUBACK 后按 FIFO 一次性 ACK N 个槽位 | **滑动窗口多条在途**：需要 msg_id→slot 映射和乱序 PUBACK 的重排序，复杂度高，留到后续版本 |
| 实时通道 | 使用 `esp_mqtt_client_enqueue`（QoS0，不入 outbox）避免调用方阻塞 | 保留 `publish`：网络抖动时会拖住 `mqtt_live_task` |
| 配置分层 | `sdkconfig.defaults` 保持 Wokwi 开发配置（可以明文，方便仿真）；新增 `sdkconfig.defaults.prod` 作为生产叠加层（TLS、仅 HTTPS OTA、镜像签名），通过 `SDKCONFIG_DEFAULTS` 叠加 | 直接改默认值：会破坏 Wokwi 开箱即跑（红线 #4） |
| 命令鉴权 | HMAC-SHA256（mbedTLS 原生），覆盖 `cmd` 正文 + 时间戳/nonce；密钥由 NVS 产测写入，**不进仓库** | 只用 TLS：Broker 上任何有权限的客户端仍然可以下发命令 |
| 固件防降级 | 镜像签名校验（`CONFIG_SECURE_SIGNED_APPS_NO_SECURE_BOOT`）+ 版本比较拒绝降级（`force` 可以覆盖），签名私钥放在仓库外 | **eFuse `secure_version` 反回滚 / Secure Boot v2**：不可逆，不适合开发板与 Wokwi，只在设计文档里给出量产建议 |
| 宿主机 C 测试 | `tests/host_c/` 用 shim 模拟 `esp_partition` / FreeRTOS 信号量 / `esp_timer` / NVS，用宿主机 gcc/clang 编译**原样的** `edge_storage.c`，由 Python `unittest` 负责编译和执行 | **IDF linux target**：不支持 Windows；**目标板 Unity**：依赖真机，不能作为 Offline Gate |
| coredump | 在 `0x720000` 之后的空闲区域追加 `coredump` 分区 | 复用 `syslog`：会破坏不变量 #2 的布局假设 |

## 4. 跨模块排雷推演

1. **两阶段提交与脏槽位检测**：magic 推迟写入后，可能出现「magic=0xFF 但正文不是 0xFF」的半写槽位。冷启动扫描时，如果只看 magic 就会把它当成空槽，下次直接覆写，造成 NOR 位冲突。所以扫描和写入前的检查**必须判断整个槽位是否全为 0xFF**，否则跳到下一个扇区。
2. **v3 格式与 OTA 回滚**：v3 固件回滚到 v1.0 固件后，旧扫描逻辑不认识 v3 魔数，会把分区当成空的从 0 开始写，v3 中尚未上传的数据就丢了（不会崩溃）。这一风险要在 4.1 的交付里明确告知，并在 OTA 自检通过之前推迟 v3 格式的首次写入（`PENDING_VERIFY` 期间继续沿用 v2 几何结构）。
3. **批量补传改变历史主题契约**：`history` 的 payload 从单个对象变成数组，云端解析器必须同步升级。默认保持单条模式，批量通过 Kconfig 开启（红线 #1 + #5）；`STATES.md` 的 `app_main` 登记块要同步更新。
4. **异步 syslog 与重启路径**：`reboot`、`rollback`、OTA 成功后的 `esp_restart()` 以及自检超时回滚，这些路径都必须先 flush，否则最后几条关键日志会丢失。panic 路径不保证 flush，由 coredump 补位。
5. **Flash 互斥锁与 NVS**：`edge_config_*` 目前在 `s_flash_mutex` 内调用 NVS，与 cache 写入形成不必要的串行。NVS 自带锁，异步日志改造时一并解耦，但不能改变不变量 #3 的「值变化才提交」语义。
6. **分区表不能通过 OTA 更新**：新增 `coredump` 分区只对整片烧录的设备生效。通过 OTA 升级的设备找不到该分区时，必须只告警、正常启动。
7. **安全配置与 Wokwi**：生产叠加层开启 TLS 和签名后，Wokwi 默认配置必须照常构建运行。CI 需要同时构建默认配置和生产配置两套。
8. **魔法常数**：批量大小、日志队列深度、槽位尺寸、扫描耗时等数值，一律先实测再在 `docs/changes/` 中定稿；`tasks.md` 只约束机制和方向。
