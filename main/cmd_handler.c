#include "cmd_handler.h"

#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_task_wdt.h"
#include "cJSON.h"
#include "sdkconfig.h"

#include "modbus_rtu.h"
#include "edge_storage.h"
#include "edge_ota.h"
#include "net_mqtt.h"
#include "gateway_ui.h"
#include "cmd_auth.h"

static const char *TAG = "cmd_handler";

#define POLL_INTERVAL_MIN_MS  GW_CFG_POLL_INTERVAL_MIN_MS
#define POLL_INTERVAL_MAX_MS  GW_CFG_POLL_INTERVAL_MAX_MS
#define RELAY_SLAVE_ADDR      0x01
#define RELAY_REG_ADDR        0x0010
#define CMD_QUEUE_DEPTH       16U
#define CMD_TASK_STACK_BYTES  5120U
#define CMD_TASK_PRIORITY     5

typedef struct {
    char payload[384];
} mqtt_cmd_msg_t;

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
        s_cmd_queue = xQueueCreate(CMD_QUEUE_DEPTH, sizeof(mqtt_cmd_msg_t));
        if (!s_cmd_queue) {
            return ESP_ERR_NO_MEM;
        }
    }
    return ESP_OK;
}

void cmd_handler_on_mqtt_cmd(const char *topic, const char *payload, size_t len)
{
    (void)topic;
    if (!s_cmd_queue || !payload || len == 0 || len >= sizeof(((mqtt_cmd_msg_t *)0)->payload)) {
        return;
    }
    mqtt_cmd_msg_t msg;
    memcpy(msg.payload, payload, len);
    msg.payload[len] = '\0';
    if (xQueueSend(s_cmd_queue, &msg, 0) != pdTRUE) {
        ESP_LOGW(TAG, "Command queue full, dropping cmd (%u bytes)", (unsigned)len);
        edge_syslog_write(GW_LOG_WARN, "CMD queue full");
    }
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

static void handle_single_command(const char *payload)
{
    ESP_LOGI(TAG, "[Core %d] Received CMD (%u bytes)",
             xPortGetCoreID(), (unsigned)strlen(payload));

    cJSON *root = cJSON_Parse(payload);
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

    bool trigger_reboot   = false;
    bool trigger_rollback = false;

    if (!root || !cJSON_IsObject(root)) {
        cJSON_AddBoolToObject(ack, "ok", false);
        cJSON_AddStringToObject(ack, "err", "invalid_json");
        edge_syslog_write(GW_LOG_WARN, "CMD err: invalid_json");
    } else {
        bool time_synced = net_mqtt_is_time_synced();
        int64_t now_sec  = time_synced ? net_mqtt_get_epoch_sec()
                                       : (esp_timer_get_time() / 1000000LL);
        const char *auth_err = NULL;
        if (!cmd_auth_verify(root, time_synced, now_sec, &auth_err)) {
            const char *code = auth_err ? auth_err : "auth_invalid_sig";
            cJSON_AddBoolToObject(ack, "ok", false);
            cJSON_AddStringToObject(ack, "err", code);
            edge_syslog_writef(GW_LOG_WARN, "CMD auth fail: %s", code);
        } else {
            cJSON *cmd_item = cJSON_GetObjectItemCaseSensitive(root, "cmd");
            if (!cJSON_IsString(cmd_item) || !cmd_item->valuestring) {
                cJSON_AddBoolToObject(ack, "ok", false);
                cJSON_AddStringToObject(ack, "err", "missing_cmd");
                edge_syslog_write(GW_LOG_WARN, "CMD err: missing_cmd");
            } else {
                const char *cmd = cmd_item->valuestring;
                cJSON_AddStringToObject(ack, "cmd", cmd);

                if (strcmp(cmd, "set_interval") == 0) {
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
                            RELAY_SLAVE_ADDR, RELAY_REG_ADDR, (uint16_t)target_state);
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
                            RELAY_SLAVE_ADDR, RELAY_REG_ADDR, def_cfg.relay_state ? 1 : 0);
                        cJSON_AddBoolToObject(ack, "ok", true);
                        cJSON_AddNumberToObject(ack, "interval_ms", (double)def_cfg.poll_interval_ms);
                        cJSON_AddNumberToObject(ack, "relay", modbus_get_relay_state() ? 1 : 0);
                        edge_syslog_write(GW_LOG_WARN, "CMD: factory_reset");
                    } else {
                        cJSON_AddBoolToObject(ack, "ok", false);
                        cJSON_AddStringToObject(ack, "err", esp_err_to_name(rerr));
                        edge_syslog_writef(GW_LOG_ERROR, "NVS reset err: %s", esp_err_to_name(rerr));
                    }
                } else if (strcmp(cmd, "get_status") == 0) {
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
                    cJSON_AddNumberToObject(ack, "uptime_s", (double)(esp_timer_get_time() / 1000000ULL));
                    cJSON_AddStringToObject(ack, "reset_reason",
                                            s_ctx.get_reset_reason_str ? s_ctx.get_reset_reason_str() : "unknown");
                    cJSON_AddBoolToObject(ack, "coredump_part",
                                          s_ctx.is_coredump_part_found ? s_ctx.is_coredump_part_found() : false);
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
        if (trigger_reboot || trigger_rollback) {
            /* Terminal commands wait for Broker PUBACK before reboot/rollback */
            cmd_handler_publish_ack_sync(ack_str);
        } else {
            cmd_handler_publish_ack(ack_str);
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
        ESP_LOGW(TAG, "Rebooting gateway on remote MQTT command...");
        vTaskDelay(pdMS_TO_TICKS(500));
        (void)edge_syslog_flush(1000);
        esp_restart();
    }
}

static void cmd_task(void *arg)
{
    (void)arg;
    ESP_ERROR_CHECK(esp_task_wdt_add(NULL));
    ESP_LOGI(TAG, "cmd_task started on Core %d", xPortGetCoreID());

    mqtt_cmd_msg_t msg;
    while (1) {
        esp_task_wdt_reset();
        s_cmd_task_alive = true;
        if (xQueueReceive(s_cmd_queue, &msg, pdMS_TO_TICKS(500)) == pdTRUE) {
            esp_task_wdt_reset();
            handle_single_command(msg.payload);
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
