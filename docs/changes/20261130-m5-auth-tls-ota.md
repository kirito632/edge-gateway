# 加固远程控制面鉴权、TLS 配置分层与端到端 OTA 安全闭环 (M5)

- **日期**：2026-11-30
- **类型**：`feature`
- **关联任务**：`.ai-tasks/20261130-m5-auth-tls-ota/task.md` (`specs/v1.1/tasks.md` 5.1–5.3)
- **涉及模块/文件**：`components/net_mqtt/`、`main/cmd_auth.{h,c}`、`main/app_main.c`、`main/Kconfig.projbuild`、`components/edge_ota/`、`sdkconfig.defaults`、`sdkconfig.defaults.prod`、`.github/workflows/ci.yml`、`tests/test_cmd_auth.py`
- **标签**：`#security` `#sntp` `#hmac-sha256` `#mqtts` `#ota` `#config-layering`

## 1. 问题 / 需求背景
- **现象或目标**：v1.0/M4 阶段默认使用公共明文 Broker 且 `cmd` 主题无鉴权，任何连上 Broker 的客户端均可触发 `ota`/`reboot`/`factory_reset`；缺少 SNTP 对时导致无法做时间窗防重放；`net_mqtt` 未为 `mqtts://` 挂载证书包；OTA 自检仅校验任务心跳与 Wi-Fi，未确认 MQTT 业务链路；`PENDING_VERIFY` 期间二次 OTA 仅报笼统 `ota_begin_failed`，且未拦截 SemVer 降级。
- **为何判定为问题 / 必要性**：存在远程任意刷写与控制面劫持风险，同时不满足 `AGENTS.md` 不变量 #4（控制面解耦安全）与 #5（双 OTA 业务级防变砖自检）。

## 2. 现状与约束分析
- **排查链路**：核对 `components/net_mqtt/net_mqtt.c`、`components/edge_ota/edge_ota.c` 与 `main/app_main.c`，确认 `MQTT_CMD_MAX_PAYLOAD` 原为 `256U` 不足以容纳带签名 OTA 指令，且 ESP-IDF Kconfig 布尔项为 `n` 时宏未定义（须使用 `#ifdef` 包装）。
- **核心约束**：必须保持 `sdkconfig.defaults` 在 Wokwi / MQTTX 下开箱免签运行（红线 #4）；严禁将任何生产 HMAC 密钥或 OTA 签名私钥写入源码、默认配置或 Git 仓库（红线 #3）。

## 3. 解决方案与设计依据
- **核心改动思路**：
  1. **SNTP 与 MQTTS**（`components/net_mqtt/net_mqtt.c::start_sntp_once`、`start_or_reconnect_mqtt`）：获 IP 后单次非阻塞启动 `esp_netif_sntp` 并暴露 `net_mqtt_is_time_synced()` / `net_mqtt_get_epoch_sec()`；识别 `mqtts://`/`wss://` 自动挂载 `esp_crt_bundle_attach`；跟踪 `MQTT_EVENT_SUBSCRIBED`/`MQTT_EVENT_PUBLISHED` 暴露 `net_mqtt_has_broker_ack()`；`MQTT_CMD_MAX_PAYLOAD` 对齐至 `384U`。
  2. **HMAC-SHA256 防重放鉴权**（`main/cmd_auth.c::cmd_auth_init`、`cmd_auth_verify`）：从只读 NVS `"gw_sec"/"cmd_hmac_key"` 加载密钥；对除 `sig` 外的顶层键按字典序规范化为紧凑 JSON，使用 mbedTLS `mbedtls_md_hmac(MBEDTLS_MD_SHA256)` 常量时间校验；结合 `CONFIG_GATEWAY_CMD_AUTH_WINDOW_S`（默认 `300s`，SNTP 未同步时退化至单调运行时间）与 16 槽位 `nonce` 防重放环（验签通过后才入环）。开发态 `CONFIG_GATEWAY_CMD_AUTH_REQUIRED=n` 允许免签但对携带 `sig` 的指令仍强制验签。
  3. **OTA 端到端闭环与防降级**（`components/edge_ota/edge_ota.c::edge_ota_start_async`、`compare_fw_versions`、`main/app_main.c::check_ota_self_test`）：`PENDING_VERIFY` 期间提前返回 `ESP_ERR_NOT_ALLOWED`（回执 `"pending_verify"`）；解析新旧镜像 SemVer，默认拒绝同版本（`same_version`）和降级（`downgrade_rejected`），`force=true` 可覆盖；自检确认升级为要求三核心任务心跳 + Wi-Fi + MQTT 连接 + `net_mqtt_has_broker_ack()`。
  4. **生产配置分层与 CI**（`sdkconfig.defaults.prod`、`.github/workflows/ci.yml`）：生产叠加层关闭明文 HTTP OTA、切至 `mqtts://`、强制指令验签并开启 `CONFIG_SECURE_SIGNED_APPS_NO_SECURE_BOOT=y`；CI 构建 `build_prod` 时用 `espsecure.py` 生成临时签名私钥并在退出时清理。
- **备选方案与取舍（Why Not）**：放弃直接修改 `sdkconfig.defaults` 开启强制验签/TLS（会破坏 Wokwi 开箱体验）；放弃 eFuse Secure Boot v2（不可逆，不适合开发板与 Wokwi，仅在量产阶段启用）。
- **兼容性与不变量核对**：守住不变量 #1–#6；`get_status` 仅向后兼容追加 `time_synced`/`epoch_s`/`cmd_auth_required`；已同步 `ai-workflow/STATES.md` 与 `ai-workflow/MEMORY.md`。

## 4. 前后效果与数据对比
| 维度 / 指标 | 改动前 (Before) | 改动后 (After) | 数据来源 / 验证条件 |
|---|---|---|---|
| 下行指令鉴权 | 无鉴权，任意客户端可执行 `ota`/`reboot` | 支持 HMAC-SHA256 + 时间窗 + 16 槽位防重放；开发态默认免签、生产态强制验签 | `tests/test_cmd_auth.py`（9 项单测全绿） |
| SNTP 对时 | 无壁钟同步 | 获 IP 非阻塞对时，未同步时平滑退化单调运行时间 | Wokwi CLI 实测 `SNTP time synchronized (epoch=1796026408)` |
| OTA 自检与拦截 | 仅查心跳 + Wi-Fi；`PENDING_VERIFY` 报 `ota_begin_failed`；不拦降级 | 新增 MQTT 连接 + Broker ACK；提前拦截 `pending_verify`；SemVer 拦截 `downgrade_rejected` | `main/app_main.c`、`components/edge_ota/edge_ota.c`、`tests/test_cmd_auth.py` |
| 固件构建体积 | 默认配置 `0x1650e0`（44% 空闲） | 默认配置 `0x166ea0`（44% 空闲）；生产已签名 `build_prod` `0x171000`（42% 空闲） | `idf.py build` 与 `build_prod` 双构建输出（零新增警告） |

## 5. 验证证据与防回归
- **守护测试**：`tests/test_cmd_auth.py`（新增 9 项，覆盖合法签名、大小写十六进制、参数篡改、重放淘汰、时间窗过期、未对时退化、开发/强制模式及 SemVer 防降级）、`tests/test_ai_workflow_sync.py`、`tests/test_c_host_suite.py`、`tests/test_dual_channel_payload.py`、`tests/test_modbus_protocol.py`（总计 21 项全绿）。
- **交付验证**：`unittest`（`PASS`, 21/21）、默认配置 `idf.py build`（`PASS`, 0 新警告）、生产叠加 `build_prod`（`PASS`, 成功生成已签名镜像并自动清理临时私钥）、Wokwi CLI 冒烟（`PASS`, SNTP 对时 + Live QoS0 + History PUBACK 正常，零 TWDT 复位）；MQTTX 签名/MQTTS/OTA 超时回滚端到端演练记为 `MANUAL`。
- **衍生沉淀**：已同步 `ai-workflow/STATES.md`（新增 `cmd_auth` 登记块并更新 `net_mqtt`/`app_main`/`edge_ota`）与 `ai-workflow/MEMORY.md`（补充 `sdkconfig.defaults.prod` 与 `"gw_sec"` 敏感清单）。
