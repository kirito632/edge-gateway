#include "cmd_handler.h"

#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_task_wdt.h"
#include "cJSON.h"
#include "sdkconfig.h"

#include "ble_gateway.h"
#include "modbus_rtu.h"
#include "edge_storage.h"
#include "edge_ota.h"
#include "net_mqtt.h"
#include "gateway_ui.h"
#include "cmd_auth.h"

static const char *TAG = "cmd_handler";

#define POLL_INTERVAL_MIN_MS  GW_CFG_POLL_INTERVAL_MIN_MS
#define POLL_INTERVAL_MAX_MS  GW_CFG_POLL_INTERVAL_MAX_MS
#define CMD_QUEUE_DEPTH       16U
#define CMD_TASK_STACK_BYTES  6144U
#define CMD_TASK_PRIORITY     5
#define BLE_SHORT_ACK_MAX_LEN 140U

typedef struct {
    cmd_source_t      source;
    uint16_t          conn_handle;
    uint32_t          conn_gen;
    ble_window_type_t window_type;
    uint16_t          payload_len;
    char              payload[BLE_GW_OPS_CMD_MAX_LEN + 1U];
} cmd_message_t;

static QueueHandle_t     s_cmd_queue       = NULL;
static TaskHandle_t      s_cmd_task_handle = NULL;
static volatile bool     s_cmd_task_alive  = false;
static cmd_handler_ctx_t s_ctx             = {0};

static uint32_t current_poll_interval_ms(void)
{
    if (s_ctx.get_poll_interval_ms) {
        return s_ctx.get_poll_interval_ms();
    }
    return GW_CFG_POLL_INTERVAL_DEFAULT_MS;
}

static esp_err_t persist_current_config(void)
{
    gateway_config_t cfg = {
        .poll_interval_ms = current_poll_interval_ms(),
        .relay_state      = modbus_get_relay_state(),
    };
    return edge_config_save(&cfg);
}

esp_err_t cmd_handler_init(const cmd_handler_ctx_t *ctx)
{
    if (!ctx) {
        return ESP_ERR_INVALID_ARG;
    }
    s_ctx = *ctx;
    if (!s_cmd_queue) {
        s_cmd_queue = xQueueCreate(CMD_QUEUE_DEPTH, sizeof(cmd_message_t));
        if (!s_cmd_queue) {
            return ESP_ERR_NO_MEM;
        }
    }
    return ESP_OK;
}

void cmd_handler_on_mqtt_cmd(const char *topic, const char *payload, size_t len)
{
    (void)topic;
    if (!s_cmd_queue || !payload || len == 0 || len >= sizeof(((cmd_message_t *)0)->payload)) {
        return;
    }
    cmd_message_t msg;
    memset(&msg, 0, sizeof(msg));
    msg.source      = CMD_SRC_MQTT;
    msg.payload_len = (uint16_t)len;
    memcpy(msg.payload, payload, len);
    msg.payload[len] = '\0';
    if (xQueueSend(s_cmd_queue, &msg, 0) != pdTRUE) {
        ESP_LOGW(TAG, "Command queue full, dropping MQTT cmd (%u bytes)", (unsigned)len);
        edge_syslog_write(GW_LOG_WARN, "CMD queue full");
    }
}

esp_err_t cmd_handler_on_ble_cmd(const char *payload,
                                 size_t len,
                                 uint16_t conn_handle,
                                 uint32_t conn_gen,
                                 ble_window_type_t window_type)
{
    if (!s_cmd_queue) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!payload || len == 0 || len >= sizeof(((cmd_message_t *)0)->payload)) {
        return ESP_ERR_INVALID_ARG;
    }
    cmd_message_t msg;
    memset(&msg, 0, sizeof(msg));
    msg.source      = CMD_SRC_BLE;
    msg.conn_handle = conn_handle;
    msg.conn_gen    = conn_gen;
    msg.window_type = window_type;
    msg.payload_len = (uint16_t)len;
    memcpy(msg.payload, payload, len);
    msg.payload[len] = '\0';

    if (xQueueSend(s_cmd_queue, &msg, 0) != pdTRUE) {
        ESP_LOGW(TAG, "Command queue full, rejecting BLE cmd (%u bytes)", (unsigned)len);
        edge_syslog_write(GW_LOG_WARN, "BLE CMD queue full");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void cmd_handler_publish_ack(const char *ack_json)
{
    if (!ack_json) {
        return;
    }
    esp_err_t err = net_mqtt_publish(CONFIG_GATEWAY_MQTT_ACK_TOPIC, ack_json);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "[Core %d] CMD ACK QoS1 enqueued: %s", xPortGetCoreID(), ack_json);
    } else {
        ESP_LOGW(TAG, "[Core %d] CMD ACK enqueue failed (%s): %s",
                 xPortGetCoreID(), esp_err_to_name(err), ack_json);
    }
}

static void cmd_handler_publish_ack_sync(const char *ack_json)
{
    if (!ack_json) {
        return;
    }
    esp_err_t err = net_mqtt_publish_qos1_sync(CONFIG_GATEWAY_MQTT_ACK_TOPIC,
                                               ack_json,
                                               CONFIG_GATEWAY_MQTT_PUBACK_TIMEOUT_MS);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "[Core %d] CMD ACK PUBACK OK (sync): %s", xPortGetCoreID(), ack_json);
    } else {
        ESP_LOGW(TAG, "[Core %d] CMD ACK sync publish failed (%s): %s",
                 xPortGetCoreID(), esp_err_to_name(err), ack_json);
    }
}

static void dispatch_ble_ack(const cmd_message_t *msg,
                             const char *req_id,
                             const cJSON *full_ack,
                             const char *full_ack_str,
                             bool force_long_result)
{
    if (!s_ctx.send_ble_ops_ack || !full_ack || !full_ack_str) {
        return;
    }

    size_t full_len = strlen(full_ack_str);
    bool use_long = force_long_result || (full_len > BLE_SHORT_ACK_MAX_LEN);

    cJSON *ok_item  = cJSON_GetObjectItemCaseSensitive(full_ack, "ok");
    cJSON *err_item = cJSON_GetObjectItemCaseSensitive(full_ack, "err");
    bool ok_val     = cJSON_IsBool(ok_item) && cJSON_IsTrue(ok_item);
    const char *err_str = (cJSON_IsString(err_item) && err_item->valuestring)
                              ? err_item->valuestring
                              : NULL;

    cJSON *short_ack = cJSON_CreateObject();
    if (!short_ack) {
        return;
    }
    cJSON_AddStringToObject(short_ack, "req_id", req_id ? req_id : "none");
    cJSON_AddBoolToObject(short_ack, "ok", ok_val);
    if (err_str) {
        cJSON_AddStringToObject(short_ack, "err", err_str);
    }
    cJSON_AddBoolToObject(short_ack, "more", use_long);

    char *short_str = cJSON_PrintUnformatted(short_ack);
    cJSON_Delete(short_ack);
    if (!short_str) {
        return;
    }

    const char *res_ptr = use_long ? full_ack_str : NULL;
    size_t res_len      = use_long ? full_len : 0U;
    esp_err_t err = s_ctx.send_ble_ops_ack(msg->conn_handle, msg->conn_gen,
                                           short_str, strlen(short_str),
                                           res_ptr, res_len);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "BLE Ops Ack enqueue failed: %s", esp_err_to_name(err));
    }
    cJSON_free(short_str);
}

static void handle_single_command(const cmd_message_t *msg)
{
    const bool is_ble = (msg->source == CMD_SRC_BLE);
    ESP_LOGI(TAG, "[Core %d] Received %s CMD (%u bytes)",
             xPortGetCoreID(), is_ble ? "BLE" : "MQTT", (unsigned)msg->payload_len);

    cJSON *root = cJSON_Parse(msg->payload);
    cJSON *ack  = cJSON_CreateObject();
    if (!ack) {
        if (root) {
            cJSON_Delete(root);
        }
        return;
    }

    char req_id_buf[32] = "none";
    if (root) {
        cJSON *req_item = cJSON_GetObjectItemCaseSensitive(root, "req_id");
        if (cJSON_IsString(req_item) && req_item->valuestring) {
            strncpy(req_id_buf, req_item->valuestring, sizeof(req_id_buf) - 1);
            req_id_buf[sizeof(req_id_buf) - 1] = '\0';
        } else if (cJSON_IsNumber(req_item)) {
            snprintf(req_id_buf, sizeof(req_id_buf), "%lld", (long long)req_item->valuedouble);
        }
    }
    cJSON_AddStringToObject(ack, "req_id", req_id_buf);

    bool trigger_reboot     = false;
    bool trigger_rollback   = false;
    bool is_get_status_cmd  = false;

    if (!root || !cJSON_IsObject(root)) {
        cJSON_AddBoolToObject(ack, "ok", false);
        cJSON_AddStringToObject(ack, "err", "invalid_json");
        edge_syslog_write(GW_LOG_WARN, "CMD err: invalid_json");
    } else {
        /* Decoupled ingress authentication:
         * - MQTT uses HMAC-SHA256 + ts + nonce anti-replay
         * - BLE uses LE SC authenticated session + characteristic perms + whitelist below
         * Note: msg->source is NEVER parsed from JSON to prevent spoofing.
         */
        bool auth_ok = true;
        if (!is_ble) {
            bool time_synced = net_mqtt_is_time_synced();
            int64_t now_sec  = time_synced ? net_mqtt_get_epoch_sec()
                                           : (esp_timer_get_time() / 1000000LL);
            const char *auth_err = NULL;
            if (!cmd_auth_verify(root, time_synced, now_sec, &auth_err)) {
                const char *code = auth_err ? auth_err : "auth_invalid_sig";
                cJSON_AddBoolToObject(ack, "ok", false);
                cJSON_AddStringToObject(ack, "err", code);
                edge_syslog_writef(GW_LOG_WARN, "CMD auth fail: %s", code);
                auth_ok = false;
            }
        }

        if (auth_ok) {
            cJSON *cmd_item = cJSON_GetObjectItemCaseSensitive(root, "cmd");
            if (!cJSON_IsString(cmd_item) || !cmd_item->valuestring) {
                cJSON_AddBoolToObject(ack, "ok", false);
                cJSON_AddStringToObject(ack, "err", "missing_cmd");
                edge_syslog_write(GW_LOG_WARN, "CMD err: missing_cmd");
            } else {
                const char *cmd = cmd_item->valuestring;
                cJSON_AddStringToObject(ack, "cmd", cmd);

                /* Enforce BLE command whitelist (design.md §2.2.3) */
                bool policy_blocked = false;
                if (is_ble) {
                    if (strcmp(cmd, "ota") == 0 ||
                        strcmp(cmd, "rollback") == 0 ||
                        strcmp(cmd, "factory_reset") == 0) {
                        cJSON_AddBoolToObject(ack, "ok", false);
                        cJSON_AddStringToObject(ack, "err", "ble_cmd_forbidden");
                        edge_syslog_writef(GW_LOG_WARN, "BLE CMD forbidden: %s", cmd);
                        policy_blocked = true;
                    } else if (strcmp(cmd, "net_reset") == 0 ||
                               strcmp(cmd, "ble_unpair_all") == 0) {
                        if (msg->window_type != BLE_WINDOW_PHYSICAL) {
                            cJSON_AddBoolToObject(ack, "ok", false);
                            cJSON_AddStringToObject(ack, "err", "PHYSICAL_WINDOW_REQUIRED");
                            edge_syslog_writef(GW_LOG_WARN, "BLE CMD %s needs PHYSICAL win", cmd);
                            policy_blocked = true;
                        }
                    }
                } else {
                    /* MQTT rejects physical-only BLE commands as unknown_cmd */
                    if (strcmp(cmd, "net_reset") == 0 ||
                        strcmp(cmd, "ble_unpair_all") == 0) {
                        cJSON_AddBoolToObject(ack, "ok", false);
                        cJSON_AddStringToObject(ack, "err", "unknown_cmd");
                        edge_syslog_writef(GW_LOG_WARN, "MQTT CMD unknown: %s", cmd);
                        policy_blocked = true;
                    } else if ((strcmp(cmd, "ota") == 0 || strcmp(cmd, "rollback") == 0) &&
                               s_ctx.is_prov_active && s_ctx.is_prov_active()) {
                        cJSON_AddBoolToObject(ack, "ok", false);
                        cJSON_AddStringToObject(ack, "err", "prov_in_progress");
                        edge_syslog_writef(GW_LOG_WARN, "CMD %s blocked: prov_in_progress", cmd);
                        policy_blocked = true;
                    }
                }

                if (policy_blocked) {
                    /* Already populated ack error */
                } else if (strcmp(cmd, "set_interval") == 0) {
                    cJSON *val_item = cJSON_GetObjectItemCaseSensitive(root, "value");
                    if (!cJSON_IsNumber(val_item) ||
                        val_item->valuedouble < (double)POLL_INTERVAL_MIN_MS ||
                        val_item->valuedouble > (double)POLL_INTERVAL_MAX_MS) {
                        cJSON_AddBoolToObject(ack, "ok", false);
                        cJSON_AddStringToObject(ack, "err", "interval_out_of_range");
                        edge_syslog_write(GW_LOG_WARN, "CMD err: interval range");
                    } else {
                        uint32_t new_ms = (uint32_t)val_item->valuedouble;
                        if (s_ctx.set_poll_interval_ms) {
                            s_ctx.set_poll_interval_ms(new_ms);
                        }
                        esp_err_t serr = persist_current_config();
                        if (serr == ESP_OK) {
                            cJSON_AddBoolToObject(ack, "ok", true);
                            cJSON_AddNumberToObject(ack, "value", (double)new_ms);
                            edge_syslog_writef(GW_LOG_INFO, "CMD: interval=%lums", (unsigned long)new_ms);
                        } else {
                            cJSON_AddBoolToObject(ack, "ok", false);
                            cJSON_AddStringToObject(ack, "err", "nvs_save_failed");
                            edge_syslog_writef(GW_LOG_ERROR, "NVS save err: %s", esp_err_to_name(serr));
                        }
                    }
                } else if (strcmp(cmd, "set_relay") == 0) {
                    cJSON *st_item = cJSON_GetObjectItemCaseSensitive(root, "state");
                    int target_state = -1;
                    if (cJSON_IsBool(st_item)) {
                        target_state = cJSON_IsTrue(st_item) ? 1 : 0;
                    } else if (cJSON_IsNumber(st_item) &&
                               (st_item->valueint == 0 || st_item->valueint == 1)) {
                        target_state = st_item->valueint;
                    }

                    if (target_state < 0) {
                        cJSON_AddBoolToObject(ack, "ok", false);
                        cJSON_AddStringToObject(ack, "err", "invalid_relay_state");
                        edge_syslog_write(GW_LOG_WARN, "CMD err: relay state");
                    } else {
                        esp_err_t werr = modbus_write_single_register(
                            MODBUS_RELAY_SLAVE_ADDR, MODBUS_RELAY_REG_ADDR, (uint16_t)target_state);
                        if (werr == ESP_OK) {
                            esp_err_t serr = persist_current_config();
                            if (serr == ESP_OK) {
                                cJSON_AddBoolToObject(ack, "ok", true);
                                cJSON_AddNumberToObject(ack, "state", modbus_get_relay_state() ? 1 : 0);
                                edge_syslog_writef(GW_LOG_INFO, "CMD: relay=%s",
                                                   modbus_get_relay_state() ? "ON" : "OFF");
                            } else {
                                cJSON_AddBoolToObject(ack, "ok", false);
                                cJSON_AddStringToObject(ack, "err", "nvs_save_failed");
                                edge_syslog_writef(GW_LOG_ERROR, "NVS save err: %s",
                                                   esp_err_to_name(serr));
                            }
                        } else {
                            cJSON_AddBoolToObject(ack, "ok", false);
                            cJSON_AddStringToObject(ack, "err", esp_err_to_name(werr));
                            edge_syslog_writef(GW_LOG_WARN, "CMD: relay fail (%s)",
                                               esp_err_to_name(werr));
                        }
                    }
                } else if (strcmp(cmd, "factory_reset") == 0) {
                    gateway_config_t def_cfg;
                    esp_err_t rerr = edge_config_reset(&def_cfg);
                    if (rerr == ESP_OK) {
                        if (s_ctx.set_poll_interval_ms) {
                            s_ctx.set_poll_interval_ms(def_cfg.poll_interval_ms);
                        }
                        (void)modbus_write_single_register(
                            MODBUS_RELAY_SLAVE_ADDR, MODBUS_RELAY_REG_ADDR, def_cfg.relay_state ? 1 : 0);
                        cJSON_AddBoolToObject(ack, "ok", true);
                        cJSON_AddNumberToObject(ack, "interval_ms", (double)def_cfg.poll_interval_ms);
                        cJSON_AddNumberToObject(ack, "relay", modbus_get_relay_state() ? 1 : 0);
                        edge_syslog_write(GW_LOG_WARN, "CMD: factory_reset");
                    } else {
                        cJSON_AddBoolToObject(ack, "ok", false);
                        cJSON_AddStringToObject(ack, "err", esp_err_to_name(rerr));
                        edge_syslog_writef(GW_LOG_ERROR, "NVS reset err: %s", esp_err_to_name(rerr));
                    }
                } else if (strcmp(cmd, "ble_adv") == 0) {
                    cJSON *en_item = cJSON_GetObjectItemCaseSensitive(root, "enable");
                    if (!cJSON_IsBool(en_item)) {
                        cJSON_AddBoolToObject(ack, "ok", false);
                        cJSON_AddStringToObject(ack, "err", "invalid_ble_adv_param");
                    } else if (cJSON_IsTrue(en_item)) {
                        if (is_ble) {
                            cJSON_AddBoolToObject(ack, "ok", false);
                            cJSON_AddStringToObject(ack, "err", "ble_cmd_forbidden");
                            edge_syslog_write(GW_LOG_WARN, "BLE CMD ble_adv(true) forbidden");
                        } else if (!s_ctx.open_ble_remote_window || !ble_gateway_is_enabled()) {
                            cJSON_AddBoolToObject(ack, "ok", false);
                            cJSON_AddStringToObject(ack, "err", "ble_disabled");
                        } else {
                            uint32_t timeout_s = 0U;
                            cJSON *t_item = cJSON_GetObjectItemCaseSensitive(root, "timeout_s");
                            if (cJSON_IsNumber(t_item) && t_item->valuedouble > 0) {
                                timeout_s = (uint32_t)t_item->valuedouble;
                            }
                            esp_err_t berr = s_ctx.open_ble_remote_window(timeout_s);
                            if (berr == ESP_OK) {
                                cJSON_AddBoolToObject(ack, "ok", true);
                                cJSON_AddStringToObject(ack, "ble_window",
                                                        ble_gateway_window_to_str(ble_gateway_get_window()));
                                edge_syslog_write(GW_LOG_INFO, "CMD: ble_adv ON (remote)");
                            } else {
                                cJSON_AddBoolToObject(ack, "ok", false);
                                cJSON_AddStringToObject(ack, "err", esp_err_to_name(berr));
                            }
                        }
                    } else {
                        if (!s_ctx.close_ble_window || !ble_gateway_is_enabled()) {
                            cJSON_AddBoolToObject(ack, "ok", false);
                            cJSON_AddStringToObject(ack, "err", "ble_disabled");
                        } else {
                            esp_err_t berr = s_ctx.close_ble_window();
                            cJSON_AddBoolToObject(ack, "ok", berr == ESP_OK);
                            if (berr != ESP_OK) {
                                cJSON_AddStringToObject(ack, "err", esp_err_to_name(berr));
                            } else {
                                edge_syslog_write(GW_LOG_INFO, "CMD: ble_adv OFF");
                            }
                        }
                    }
                } else if (strcmp(cmd, "net_reset") == 0) {
                    if (s_ctx.is_prov_active && s_ctx.is_prov_active()) {
                        cJSON_AddBoolToObject(ack, "ok", false);
                        cJSON_AddStringToObject(ack, "err", "prov_in_progress");
                        edge_syslog_write(GW_LOG_WARN, "BLE CMD net_reset blocked: prov_in_progress");
                    } else if (!s_ctx.request_net_reset) {
                        cJSON_AddBoolToObject(ack, "ok", false);
                        cJSON_AddStringToObject(ack, "err", "not_supported");
                    } else {
                        esp_err_t nerr = s_ctx.request_net_reset();
                        if (nerr == ESP_OK) {
                            cJSON_AddBoolToObject(ack, "ok", true);
                            edge_syslog_write(GW_LOG_WARN, "BLE CMD: net_reset");
                        } else {
                            cJSON_AddBoolToObject(ack, "ok", false);
                            cJSON_AddStringToObject(ack, "err", esp_err_to_name(nerr));
                        }
                    }
                } else if (strcmp(cmd, "ble_unpair_all") == 0) {
                    if (!s_ctx.unpair_ble_all || !ble_gateway_is_enabled()) {
                        cJSON_AddBoolToObject(ack, "ok", false);
                        cJSON_AddStringToObject(ack, "err", "ble_disabled");
                    } else {
                        esp_err_t uerr = s_ctx.unpair_ble_all();
                        if (uerr == ESP_OK) {
                            cJSON_AddBoolToObject(ack, "ok", true);
                            edge_syslog_write(GW_LOG_WARN, "BLE CMD: ble_unpair_all");
                        } else {
                            cJSON_AddBoolToObject(ack, "ok", false);
                            cJSON_AddStringToObject(ack, "err", esp_err_to_name(uerr));
                        }
                    }
                } else if (strcmp(cmd, "get_status") == 0) {
                    is_get_status_cmd = true;
                    edge_ota_info_t ota_info;
                    edge_ota_get_info(&ota_info);
                    cJSON_AddBoolToObject(ack, "ok", true);
                    cJSON_AddStringToObject(ack, "fw_ver", ota_info.fw_version);
                    cJSON_AddStringToObject(ack, "partition", ota_info.partition_label);
                    cJSON_AddStringToObject(ack, "ota_state", ota_info.ota_state_str);
                    cJSON_AddBoolToObject(ack, "rollback_possible", ota_info.rollback_available);
                    cJSON_AddNumberToObject(ack, "boot_id", (double)edge_storage_get_boot_id());
                    cJSON_AddNumberToObject(ack, "interval_ms", (double)current_poll_interval_ms());
                    cJSON_AddNumberToObject(ack, "relay", modbus_get_relay_state() ? 1 : 0);
                    cJSON_AddNumberToObject(ack, "cache_pending", (double)edge_cache_pending_count());
                    cJSON_AddNumberToObject(ack, "cache_drained", (double)edge_cache_total_drained());
                    cJSON_AddNumberToObject(ack, "free_heap", (double)esp_get_free_heap_size());
                    cJSON_AddNumberToObject(ack, "min_free_heap", (double)esp_get_minimum_free_heap_size());
                    /* v1.4 internal SRAM / DMA / PSRAM & BLE / Provisioning diagnostics */
                    cJSON_AddNumberToObject(ack, "internal_free_heap",
                                            (double)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
                    cJSON_AddNumberToObject(ack, "internal_min_free_heap",
                                            (double)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
                    cJSON_AddNumberToObject(ack, "internal_largest_block",
                                            (double)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
                    cJSON_AddNumberToObject(ack, "internal_dma_free_heap",
                                            (double)heap_caps_get_free_size(MALLOC_CAP_DMA));
                    cJSON_AddNumberToObject(ack, "psram_free_heap",
                                            (double)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
                    cJSON_AddBoolToObject(ack, "ble_enabled", ble_gateway_is_enabled());
                    cJSON_AddBoolToObject(ack, "ble_connected", ble_gateway_is_connected());
                    cJSON_AddBoolToObject(ack, "ble_advertising", ble_gateway_is_advertising());
                    cJSON_AddStringToObject(ack, "ble_window",
                                            ble_gateway_window_to_str(ble_gateway_get_window()));
                    cJSON_AddStringToObject(ack, "prov_state",
                                            s_ctx.get_prov_state_str ? s_ctx.get_prov_state_str() : "IDLE");
                    cJSON_AddNumberToObject(ack, "uptime_s", (double)(esp_timer_get_time() / 1000000ULL));
                    cJSON_AddStringToObject(ack, "reset_reason",
                                            s_ctx.get_reset_reason_str ? s_ctx.get_reset_reason_str() : "unknown");
                    cJSON_AddBoolToObject(ack, "coredump_part",
                                          s_ctx.is_coredump_part_found ? s_ctx.is_coredump_part_found() : false);
                    cmd_coredump_summary_t cd_sum;
                    memset(&cd_sum, 0, sizeof(cd_sum));
                    bool cd_valid = (s_ctx.get_coredump_summary && s_ctx.get_coredump_summary(&cd_sum));
                    cJSON_AddBoolToObject(ack, "coredump_valid", cd_valid);
                    if (cd_valid) {
                        cJSON *crash_obj = cJSON_AddObjectToObject(ack, "last_crash");
                        if (crash_obj) {
                            char pc_buf[16];
                            snprintf(pc_buf, sizeof(pc_buf), "0x%08lx", (unsigned long)cd_sum.pc);
                            cJSON_AddStringToObject(crash_obj, "task", cd_sum.task);
                            cJSON_AddStringToObject(crash_obj, "pc", pc_buf);
                            cJSON_AddNumberToObject(crash_obj, "cause", (double)cd_sum.cause);
                        }
                    }
                    cJSON_AddBoolToObject(ack, "time_synced", net_mqtt_is_time_synced());
                    cJSON_AddNumberToObject(ack, "epoch_s", (double)net_mqtt_get_epoch_sec());
                    cJSON_AddBoolToObject(ack, "cmd_auth_required", CMD_AUTH_REQUIRED_FLAG ? true : false);
                    cJSON *stack_hwm = cJSON_AddObjectToObject(ack, "stack_hwm");
                    if (stack_hwm) {
                        cJSON_AddNumberToObject(stack_hwm, "sensor_poll",
                                                (double)(s_ctx.get_sensor_stack_hwm_bytes ? s_ctx.get_sensor_stack_hwm_bytes() : 0));
                        cJSON_AddNumberToObject(stack_hwm, "mqtt_live",
                                                (double)(s_ctx.get_mqtt_live_stack_hwm_bytes ? s_ctx.get_mqtt_live_stack_hwm_bytes() : 0));
                        cJSON_AddNumberToObject(stack_hwm, "mqtt_upload",
                                                (double)(s_ctx.get_mqtt_upload_stack_hwm_bytes ? s_ctx.get_mqtt_upload_stack_hwm_bytes() : 0));
                        cJSON_AddNumberToObject(stack_hwm, "cmd_task", (double)cmd_handler_get_stack_hwm_bytes());
                        cJSON_AddNumberToObject(stack_hwm, "syslog_wr", (double)edge_syslog_get_task_stack_hwm_bytes());
                        if (s_ctx.get_prov_worker_stack_hwm_bytes) {
                            uint32_t phwm = s_ctx.get_prov_worker_stack_hwm_bytes();
                            if (phwm > 0U) {
                                cJSON_AddNumberToObject(stack_hwm, "prov_worker", (double)phwm);
                            }
                        }
                        if (s_ctx.get_ble_tx_stack_hwm_bytes) {
                            uint32_t bhwm = s_ctx.get_ble_tx_stack_hwm_bytes();
                            if (bhwm > 0U) {
                                cJSON_AddNumberToObject(stack_hwm, "ble_tx", (double)bhwm);
                            }
                        }
#if CONFIG_GATEWAY_UI_ENABLE
                        cJSON_AddNumberToObject(stack_hwm, "ui_ctrl", (double)gateway_ui_get_ctrl_stack_hwm_bytes());
#endif
                    }
                    edge_syslog_write(GW_LOG_INFO, "CMD: get_status");
                } else if (strcmp(cmd, "ota") == 0) {
                    cJSON *url_item   = cJSON_GetObjectItemCaseSensitive(root, "url");
                    cJSON *force_item = cJSON_GetObjectItemCaseSensitive(root, "force");
                    const char *url = (cJSON_IsString(url_item) && url_item->valuestring &&
                                       url_item->valuestring[0] != '\0')
                                          ? url_item->valuestring
                                          : CONFIG_GATEWAY_OTA_DEFAULT_URL;
                    bool force = cJSON_IsBool(force_item) && cJSON_IsTrue(force_item);
                    if (!url || url[0] == '\0') {
                        cJSON_AddBoolToObject(ack, "ok", false);
                        cJSON_AddStringToObject(ack, "err", "missing_url");
                        edge_syslog_write(GW_LOG_WARN, "CMD err: ota missing_url");
                    } else {
                        char target_part[17] = {0};
                        esp_err_t oerr = edge_ota_start_async(
                            url, force, CONFIG_GATEWAY_OTA_HTTP_TIMEOUT_MS,
                            s_ctx.ota_done_cb, s_ctx.ota_done_ctx, target_part, sizeof(target_part));
                        if (oerr == ESP_OK) {
                            cJSON_AddBoolToObject(ack, "ok", true);
                            cJSON_AddStringToObject(ack, "status", "started");
                            cJSON_AddStringToObject(ack, "target_partition", target_part);
                            edge_syslog_writef(GW_LOG_INFO, "CMD: ota -> %s", target_part);
                        } else if (oerr == ESP_ERR_INVALID_ARG) {
                            cJSON_AddBoolToObject(ack, "ok", false);
                            cJSON_AddStringToObject(ack, "err", "invalid_url");
                            edge_syslog_write(GW_LOG_WARN, "CMD err: ota invalid_url");
                        } else if (oerr == ESP_ERR_NOT_ALLOWED) {
                            cJSON_AddBoolToObject(ack, "ok", false);
                            cJSON_AddStringToObject(ack, "err", "pending_verify");
                            edge_syslog_write(GW_LOG_WARN, "CMD err: ota pending_verify");
                        } else if (oerr == ESP_ERR_INVALID_STATE) {
                            cJSON_AddBoolToObject(ack, "ok", false);
                            cJSON_AddStringToObject(ack, "err", "ota_busy");
                            edge_syslog_write(GW_LOG_WARN, "CMD err: ota_busy");
                        } else {
                            cJSON_AddBoolToObject(ack, "ok", false);
                            cJSON_AddStringToObject(ack, "err", "ota_start_failed");
                            edge_syslog_writef(GW_LOG_ERROR, "OTA start err: %s", esp_err_to_name(oerr));
                        }
                    }
                } else if (strcmp(cmd, "rollback") == 0) {
                    edge_ota_info_t ota_info;
                    edge_ota_get_info(&ota_info);
                    if (!ota_info.rollback_available) {
                        cJSON_AddBoolToObject(ack, "ok", false);
                        cJSON_AddStringToObject(ack, "err", "no_rollback_partition");
                        edge_syslog_write(GW_LOG_WARN, "CMD err: no rollback slot");
                    } else {
                        cJSON_AddBoolToObject(ack, "ok", true);
                        cJSON_AddStringToObject(ack, "status", "rolling_back");
                        edge_syslog_write(GW_LOG_WARN, "CMD: rollback");
                        trigger_rollback = true;
                    }
                } else if (strcmp(cmd, "reboot") == 0) {
                    cJSON_AddBoolToObject(ack, "ok", true);
                    edge_syslog_write(GW_LOG_WARN, "CMD: reboot");
                    trigger_reboot = true;
                } else {
                    cJSON_AddBoolToObject(ack, "ok", false);
                    cJSON_AddStringToObject(ack, "err", "unknown_cmd");
                    edge_syslog_writef(GW_LOG_WARN, "CMD err: unknown '%s'", cmd);
                }
            }
        }
    }

    char *ack_str = cJSON_PrintUnformatted(ack);
    if (ack_str) {
        if (is_ble) {
            dispatch_ble_ack(msg, req_id_buf, ack, ack_str, is_get_status_cmd);
            if (trigger_reboot && s_ctx.wait_ble_notify_tx) {
                (void)s_ctx.wait_ble_notify_tx(1500U);
            }
        } else {
            if (trigger_reboot || trigger_rollback) {
                /* Terminal commands wait for Broker PUBACK before reboot/rollback */
                cmd_handler_publish_ack_sync(ack_str);
            } else {
                cmd_handler_publish_ack(ack_str);
            }
        }
        cJSON_free(ack_str);
    }
    cJSON_Delete(ack);
    if (root) {
        cJSON_Delete(root);
    }

    if (trigger_rollback) {
        ESP_LOGW(TAG, "Rolling back firmware on remote MQTT command...");
        vTaskDelay(pdMS_TO_TICKS(500));
        (void)edge_ota_rollback_and_reboot("remote cmd");
    } else if (trigger_reboot) {
        ESP_LOGW(TAG, "Rebooting gateway on %s command...", is_ble ? "BLE" : "MQTT");
        vTaskDelay(pdMS_TO_TICKS(is_ble ? 200 : 500));
        (void)edge_syslog_flush(1000);
        esp_restart();
    }
}

static void cmd_task(void *arg)
{
    (void)arg;
    ESP_ERROR_CHECK(esp_task_wdt_add(NULL));
    ESP_LOGI(TAG, "cmd_task started on Core %d", xPortGetCoreID());

    cmd_message_t msg;
    while (1) {
        esp_task_wdt_reset();
        s_cmd_task_alive = true;
        if (xQueueReceive(s_cmd_queue, &msg, pdMS_TO_TICKS(500)) == pdTRUE) {
            esp_task_wdt_reset();
            handle_single_command(&msg);
        }
    }
}

esp_err_t cmd_handler_start(void)
{
    if (!s_cmd_queue) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_cmd_task_handle) {
        return ESP_OK;
    }
    if (xTaskCreatePinnedToCore(cmd_task, "cmd_task", CMD_TASK_STACK_BYTES, NULL,
                                CMD_TASK_PRIORITY, &s_cmd_task_handle, 0) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

bool cmd_handler_is_alive(void)
{
    return s_cmd_task_alive;
}

uint32_t cmd_handler_get_stack_hwm_bytes(void)
{
    if (!s_cmd_task_handle) {
        return 0;
    }
    return (uint32_t)(uxTaskGetStackHighWaterMark(s_cmd_task_handle) * sizeof(StackType_t));
}
