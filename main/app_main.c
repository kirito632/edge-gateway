#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_task_wdt.h"
#include "driver/gpio.h"
#include "driver/uart.h"
#include "cJSON.h"
#include "sdkconfig.h"

#include "modbus_rtu.h"
#include "edge_storage.h"
#include "edge_ota.h"
#include "net_mqtt.h"
#include "gateway_ui.h"
#include "cmd_auth.h"

static const char *TAG = "app_main";

#define POLL_INTERVAL_MIN_MS  GW_CFG_POLL_INTERVAL_MIN_MS
#define POLL_INTERVAL_MAX_MS  GW_CFG_POLL_INTERVAL_MAX_MS
#define RELAY_SLAVE_ADDR      0x01
#define RELAY_REG_ADDR        0x0010

typedef struct {
    char payload[384];
} mqtt_cmd_msg_t;

typedef edge_telemetry_record_t telemetry_record_t;

static QueueHandle_t     s_live_queue        = NULL;
static QueueHandle_t     s_history_queue     = NULL;
static QueueHandle_t     s_cmd_queue         = NULL;
static uint32_t          s_telemetry_seq     = 0;
static uint32_t          s_mqtt_pub_cnt      = 0;
static volatile uint32_t s_cache_drop_cnt    = 0;
static volatile uint32_t s_poll_interval_ms  = GW_CFG_POLL_INTERVAL_DEFAULT_MS;
static volatile bool     s_sensor_task_alive = false;
static volatile bool     s_mqtt_task_alive   = false;
static volatile bool     s_live_task_alive   = false;
static bool              s_ota_self_test_done = false;
static int64_t           s_boot_time_us      = 0;
static esp_reset_reason_t s_reset_reason     = ESP_RST_UNKNOWN;
static bool              s_coredump_part_found = false;
static TaskHandle_t      s_sensor_task_handle      = NULL;
static TaskHandle_t      s_mqtt_live_task_handle   = NULL;
static TaskHandle_t      s_mqtt_upload_task_handle = NULL;

static const char *reset_reason_to_str(esp_reset_reason_t reason)
{
    switch (reason) {
    case ESP_RST_POWERON:    return "poweron";
    case ESP_RST_EXT:        return "ext";
    case ESP_RST_SW:         return "sw";
    case ESP_RST_PANIC:      return "panic";
    case ESP_RST_INT_WDT:    return "int_wdt";
    case ESP_RST_TASK_WDT:   return "task_wdt";
    case ESP_RST_WDT:        return "wdt";
    case ESP_RST_DEEPSLEEP:  return "deepsleep";
    case ESP_RST_BROWNOUT:   return "brownout";
    case ESP_RST_SDIO:       return "sdio";
    case ESP_RST_USB:        return "usb";
    case ESP_RST_JTAG:       return "jtag";
    case ESP_RST_EFUSE:      return "efuse";
    case ESP_RST_PWR_GLITCH: return "pwr_glitch";
    case ESP_RST_CPU_LOCKUP: return "cpu_lockup";
    default:                 return "unknown";
    }
}

static bool is_abnormal_reset_reason(esp_reset_reason_t reason)
{
    return reason == ESP_RST_PANIC ||
           reason == ESP_RST_INT_WDT ||
           reason == ESP_RST_TASK_WDT ||
           reason == ESP_RST_WDT ||
           reason == ESP_RST_BROWNOUT ||
           reason == ESP_RST_PWR_GLITCH ||
           reason == ESP_RST_CPU_LOCKUP;
}

static uint32_t task_stack_hwm_bytes(TaskHandle_t handle)
{
    if (!handle) {
        return 0;
    }
    return (uint32_t)(uxTaskGetStackHighWaterMark(handle) * sizeof(StackType_t));
}

static int format_telemetry_json(const telemetry_record_t *rec, char *buf, size_t buf_size)
{
    return snprintf(buf, buf_size,
                    "{\"boot\":%lu,\"seq\":%lu,\"temp\":%.1f,\"humi\":%.1f,\"light\":%.0f,\"relay\":%d,\"ts\":%lu,\"q\":%u}",
                    (unsigned long)rec->boot_id,
                    (unsigned long)rec->seq,
                    rec->temperature,
                    rec->humidity,
                    rec->light_lux,
                    rec->relay_state ? 1 : 0,
                    (unsigned long)rec->timestamp_ms,
                    (unsigned)rec->quality_mask);
}

static esp_err_t persist_current_config(void)
{
    gateway_config_t cfg = {
        .poll_interval_ms = s_poll_interval_ms,
        .relay_state      = modbus_get_relay_state(),
    };
    return edge_config_save(&cfg);
}

static void on_mqtt_cmd(const char *topic, const char *payload, size_t len)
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

static void publish_cmd_ack(const char *ack_json)
{
    if (!ack_json) return;
    esp_err_t err = net_mqtt_publish_qos1_sync(CONFIG_GATEWAY_MQTT_ACK_TOPIC,
                                               ack_json,
                                               CONFIG_GATEWAY_MQTT_PUBACK_TIMEOUT_MS);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "[Core %d] CMD ACK PUBACK OK: %s", xPortGetCoreID(), ack_json);
    } else {
        ESP_LOGW(TAG, "[Core %d] CMD ACK publish failed (%s): %s",
                 xPortGetCoreID(), esp_err_to_name(err), ack_json);
    }
}

static void on_ota_done(esp_err_t result, const char *new_version,
                        const char *err_msg, void *user_ctx)
{
    (void)user_ctx;
    cJSON *ack = cJSON_CreateObject();
    if (!ack) {
        return;
    }
    cJSON_AddStringToObject(ack, "cmd", "ota_result");
    cJSON_AddBoolToObject(ack, "ok", result == ESP_OK);
    if (new_version && new_version[0] != '\0') {
        cJSON_AddStringToObject(ack, "new_ver", new_version);
    }
    if (result == ESP_OK) {
        cJSON_AddStringToObject(ack, "status", "rebooting");
    } else {
        cJSON_AddStringToObject(ack, "err", err_msg ? err_msg : esp_err_to_name(result));
    }

    char *ack_str = cJSON_PrintUnformatted(ack);
    if (ack_str) {
        publish_cmd_ack(ack_str);
        cJSON_free(ack_str);
    }
    cJSON_Delete(ack);
}

static void check_ota_self_test(void)
{
    if (s_ota_self_test_done) {
        return;
    }
    if (!edge_ota_is_pending_verify()) {
        s_ota_self_test_done = true;
        return;
    }

    if (s_sensor_task_alive && s_mqtt_task_alive && s_live_task_alive &&
        net_mqtt_is_wifi_connected() && net_mqtt_is_connected() && net_mqtt_has_broker_ack()) {
        if (edge_ota_confirm_valid() == ESP_OK) {
            edge_storage_set_ota_pending_verify(false);
            s_ota_self_test_done = true;
        }
        return;
    }

    int64_t elapsed_us = esp_timer_get_time() - s_boot_time_us;
    int64_t timeout_us = (int64_t)CONFIG_GATEWAY_OTA_SELF_TEST_TIMEOUT_S * 1000000LL;
    if (elapsed_us >= timeout_us) {
        ESP_LOGE(TAG, "OTA self-test timed out (%ds): sensor=%d mqtt_task=%d live_task=%d wifi=%d mqtt=%d broker_ack=%d",
                 CONFIG_GATEWAY_OTA_SELF_TEST_TIMEOUT_S,
                 s_sensor_task_alive ? 1 : 0,
                 s_mqtt_task_alive ? 1 : 0,
                 s_live_task_alive ? 1 : 0,
                 net_mqtt_is_wifi_connected() ? 1 : 0,
                 net_mqtt_is_connected() ? 1 : 0,
                 net_mqtt_has_broker_ack() ? 1 : 0);
        esp_err_t rerr = edge_ota_rollback_and_reboot("self-test timeout");
        if (rerr != ESP_OK) {
            /* Prevent tight log loop if no valid rollback partition exists */
            s_ota_self_test_done = true;
        }
    }
}

static void handle_single_command(const char *payload)
{
    ESP_LOGI(TAG, "[Core %d] Received CMD (%u bytes)",
             xPortGetCoreID(), (unsigned)strlen(payload));

    cJSON *root = cJSON_Parse(payload);
    cJSON *ack  = cJSON_CreateObject();
    if (!ack) {
        if (root) cJSON_Delete(root);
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
                    s_poll_interval_ms = new_ms;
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
                    s_poll_interval_ms = def_cfg.poll_interval_ms;
                    (void)modbus_write_single_register(
                        RELAY_SLAVE_ADDR, RELAY_REG_ADDR, def_cfg.relay_state ? 1 : 0);
                    cJSON_AddBoolToObject(ack, "ok", true);
                    cJSON_AddNumberToObject(ack, "interval_ms", (double)s_poll_interval_ms);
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
                cJSON_AddNumberToObject(ack, "interval_ms", (double)s_poll_interval_ms);
                cJSON_AddNumberToObject(ack, "relay", modbus_get_relay_state() ? 1 : 0);
                cJSON_AddNumberToObject(ack, "cache_pending", (double)edge_cache_pending_count());
                cJSON_AddNumberToObject(ack, "cache_drained", (double)edge_cache_total_drained());
                cJSON_AddNumberToObject(ack, "free_heap", (double)esp_get_free_heap_size());
                cJSON_AddNumberToObject(ack, "min_free_heap", (double)esp_get_minimum_free_heap_size());
                cJSON_AddNumberToObject(ack, "uptime_s", (double)(esp_timer_get_time() / 1000000ULL));
                cJSON_AddStringToObject(ack, "reset_reason", reset_reason_to_str(s_reset_reason));
                cJSON_AddBoolToObject(ack, "coredump_part", s_coredump_part_found);
                cJSON_AddBoolToObject(ack, "time_synced", net_mqtt_is_time_synced());
                cJSON_AddNumberToObject(ack, "epoch_s", (double)net_mqtt_get_epoch_sec());
                cJSON_AddBoolToObject(ack, "cmd_auth_required", CMD_AUTH_REQUIRED_FLAG ? true : false);
                cJSON *stack_hwm = cJSON_AddObjectToObject(ack, "stack_hwm");
                if (stack_hwm) {
                    cJSON_AddNumberToObject(stack_hwm, "sensor_poll", (double)task_stack_hwm_bytes(s_sensor_task_handle));
                    cJSON_AddNumberToObject(stack_hwm, "mqtt_live", (double)task_stack_hwm_bytes(s_mqtt_live_task_handle));
                    cJSON_AddNumberToObject(stack_hwm, "mqtt_upload", (double)task_stack_hwm_bytes(s_mqtt_upload_task_handle));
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
                        on_ota_done, NULL, target_part, sizeof(target_part));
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
        publish_cmd_ack(ack_str);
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

static void process_pending_commands(void)
{
    mqtt_cmd_msg_t msg;
    while (s_cmd_queue && xQueueReceive(s_cmd_queue, &msg, 0) == pdTRUE) {
        esp_task_wdt_reset();
        handle_single_command(msg.payload);
    }
}

static void push_ui_snapshot(const gateway_telemetry_t *t)
{
#if CONFIG_GATEWAY_UI_ENABLE
    gateway_ui_state_t st = {
        .telemetry      = *t,
        .mqtt_pub_cnt   = s_mqtt_pub_cnt,
        .cache_pending  = edge_cache_pending_count(),
        .cache_drained  = edge_cache_total_drained(),
        .wifi_connected = net_mqtt_is_wifi_connected(),
        .mqtt_connected = net_mqtt_is_connected(),
        .sim_offline    = net_mqtt_is_sim_offline(),
    };
    gateway_ui_update_state(&st);
#else
    (void)t;
#endif
}

static void sensor_poll_task(void *arg)
{
    ESP_ERROR_CHECK(esp_task_wdt_add(NULL));
    ESP_LOGI(TAG, "sensor_poll_task started on Core %d", xPortGetCoreID());

    gateway_telemetry_t telemetry = {0};
    TickType_t cycle_start = xTaskGetTickCount();

    while (1) {
        esp_task_wdt_reset();
        modbus_poll_all(&telemetry);
        s_sensor_task_alive = true;

        s_telemetry_seq = (s_telemetry_seq >= 0xFFFFFFFEU) ? 1U : (s_telemetry_seq + 1U);
        telemetry_record_t rec = {
            .boot_id      = edge_storage_get_boot_id(),
            .seq          = s_telemetry_seq,
            .timestamp_ms = telemetry.timestamp_ms,
            .temperature  = telemetry.temperature,
            .humidity     = telemetry.humidity,
            .light_lux    = telemetry.light_lux,
            .relay_state  = modbus_get_relay_state(),
            .quality_mask = telemetry.quality_mask,
        };

        ESP_LOGI(TAG, "[Core %d] Sample (boot=%lu seq=%lu): temp=%.1fC humi=%.1f%% light=%.0flx relay=%d",
                 xPortGetCoreID(), (unsigned long)rec.boot_id, (unsigned long)rec.seq,
                 rec.temperature, rec.humidity, rec.light_lux, rec.relay_state ? 1 : 0);

        /* Live channel: latest-wins snapshot (never blocks) */
        xQueueOverwrite(s_live_queue, &rec);

        /* History channel: bounded FIFO queue (non-blocking to protect Core 1 cadence) */
        if (xQueueSend(s_history_queue, &rec, 0) != pdTRUE) {
            s_cache_drop_cnt++;
            ESP_LOGW(TAG, "[Core %d] History queue full, dropping boot=%lu seq=%lu (drops=%lu)",
                     xPortGetCoreID(), (unsigned long)rec.boot_id, (unsigned long)rec.seq,
                     (unsigned long)s_cache_drop_cnt);
            edge_syslog_write(GW_LOG_WARN, "History queue full");
        }

        push_ui_snapshot(&telemetry);

        /* Absolute-deadline sleep in <=500ms slices: eliminates poll-duration drift
         * while responding immediately if s_poll_interval_ms is dynamically reduced. */
        while (1) {
            TickType_t now = xTaskGetTickCount();
            TickType_t interval_ticks = pdMS_TO_TICKS(s_poll_interval_ms);
            if (interval_ticks == 0) {
                interval_ticks = 1;
            }
            TickType_t target = cycle_start + interval_ticks;
            int32_t diff = (int32_t)(target - now);
            if (diff <= 0) {
                cycle_start = ((-diff) > (int32_t)interval_ticks) ? now : target;
                break;
            }
            TickType_t max_slice = pdMS_TO_TICKS(500);
            TickType_t step = ((TickType_t)diff > max_slice) ? max_slice : (TickType_t)diff;
            vTaskDelay(step);
            esp_task_wdt_reset();
        }
    }
}

static void mqtt_live_task(void *arg)
{
    ESP_ERROR_CHECK(esp_task_wdt_add(NULL));
    ESP_LOGI(TAG, "mqtt_live_task started on Core %d", xPortGetCoreID());

    telemetry_record_t rec = {0};
    char json_buf[128];

    while (1) {
        esp_task_wdt_reset();
        s_live_task_alive = true;

        if (xQueueReceive(s_live_queue, &rec, pdMS_TO_TICKS(200)) == pdTRUE) {
            if (!net_mqtt_is_connected()) {
                continue;
            }
            int len = format_telemetry_json(&rec, json_buf, sizeof(json_buf));
            if (len <= 0 || (size_t)len >= sizeof(json_buf)) {
                continue;
            }
            esp_err_t pub_err = net_mqtt_publish_qos0(CONFIG_GATEWAY_MQTT_LIVE_TOPIC, json_buf);
            if (pub_err == ESP_OK) {
                ESP_LOGI(TAG, "[Core %d] Live MQTT QoS0 OK (boot=%lu seq=%lu): %s",
                         xPortGetCoreID(), (unsigned long)rec.boot_id,
                         (unsigned long)rec.seq, json_buf);
            } else {
                ESP_LOGW(TAG, "[Core %d] Live MQTT QoS0 failed (%s)",
                         xPortGetCoreID(), esp_err_to_name(pub_err));
            }
        }
    }
}

static void mqtt_upload_task(void *arg)
{
    ESP_ERROR_CHECK(esp_task_wdt_add(NULL));
    ESP_LOGI(TAG, "mqtt_upload_task started on Core %d", xPortGetCoreID());

    telemetry_record_t rec = {0};
    gateway_telemetry_t last_ui_telemetry = {0};
    char json_buf[128];
    char cached_buf[128];
    bool was_offline_caching = false;

    while (1) {
        esp_task_wdt_reset();
        s_mqtt_task_alive = true;
        check_ota_self_test();
        process_pending_commands();

#if !CONFIG_GATEWAY_UI_ENABLE && (CONFIG_GATEWAY_SIM_OFFLINE_SW_PIN >= 0)
        /* If UI is disabled, still poll the simulated offline switch here */
        net_mqtt_set_sim_offline(gpio_get_level(CONFIG_GATEWAY_SIM_OFFLINE_SW_PIN) == 0);
#endif

        /* If connected with Flash backlog, poll queue without blocking so backfill stays brisk */
        TickType_t wait_ticks = (net_mqtt_is_connected() && edge_cache_has_data())
                                    ? 0
                                    : pdMS_TO_TICKS(200);
        bool ui_dirty = false;

        while (xQueueReceive(s_history_queue, &rec, wait_ticks) == pdTRUE) {
            wait_ticks = 0;
            last_ui_telemetry.temperature  = rec.temperature;
            last_ui_telemetry.humidity     = rec.humidity;
            last_ui_telemetry.light_lux    = rec.light_lux;
            last_ui_telemetry.timestamp_ms = rec.timestamp_ms;
            ui_dirty = true;

            int len = format_telemetry_json(&rec, json_buf, sizeof(json_buf));
            if (len <= 0 || (size_t)len >= sizeof(json_buf)) {
                continue;
            }

            if (net_mqtt_is_connected() && !edge_cache_has_data()) {
                /* Online and caught up: publish directly to history topic (QoS 1) without Flash wear */
                was_offline_caching = false;
                esp_err_t pub_err = net_mqtt_publish_qos1_sync(
                    CONFIG_GATEWAY_MQTT_HISTORY_TOPIC, json_buf,
                    CONFIG_GATEWAY_MQTT_PUBACK_TIMEOUT_MS);
                if (pub_err == ESP_OK) {
                    s_mqtt_pub_cnt++;
                    ESP_LOGI(TAG, "[Core %d] History MQTT PUBACK OK (#%lu): %s",
                             xPortGetCoreID(), (unsigned long)s_mqtt_pub_cnt, json_buf);
                } else {
                    esp_err_t push_err = edge_cache_push_record(&rec);
                    if (push_err == ESP_OK) {
                        ESP_LOGW(TAG, "[Core %d] History PUBACK failed (%s) -> Flash FIFO (pending=%lu)",
                                 xPortGetCoreID(), esp_err_to_name(pub_err),
                                 (unsigned long)edge_cache_pending_count());
                    } else {
                        s_cache_drop_cnt++;
                        ESP_LOGE(TAG, "[Core %d] History PUBACK failed (%s) & Flash push failed (%s, drops=%lu)",
                                 xPortGetCoreID(), esp_err_to_name(pub_err),
                                 esp_err_to_name(push_err), (unsigned long)s_cache_drop_cnt);
                        edge_syslog_writef(GW_LOG_ERROR, "Cache push fail (%s)",
                                           esp_err_to_name(push_err));
                    }
                }
            } else {
                /* Offline OR backlog pending: append to Flash tail to preserve strict history FIFO */
                esp_err_t push_err = edge_cache_push_record(&rec);
                uint32_t pending = edge_cache_pending_count();
                if (push_err == ESP_OK) {
                    ESP_LOGW(TAG, "[Core %d] History -> Flash FIFO (pending=%lu): %s",
                             xPortGetCoreID(), (unsigned long)pending, json_buf);
                    if (!was_offline_caching || (pending % 5 == 0)) {
                        edge_syslog_writef(GW_LOG_WARN, "Cache push (cnt=%lu)",
                                           (unsigned long)pending);
                        was_offline_caching = true;
                    }
                } else {
                    s_cache_drop_cnt++;
                    ESP_LOGE(TAG, "[Core %d] Flash cache push failed: %s (drops=%lu)",
                             xPortGetCoreID(), esp_err_to_name(push_err),
                             (unsigned long)s_cache_drop_cnt);
                    edge_syslog_writef(GW_LOG_ERROR, "Cache push fail (%s)",
                                       esp_err_to_name(push_err));
                }
            }

            esp_task_wdt_reset();
        }

        /* Drain a bounded batch from Flash FIFO when online; only ACK after broker PUBACK */
        if (net_mqtt_is_connected() && edge_cache_has_data()) {
            was_offline_caching = false;
            int drained = 0;

            if (edge_cache_is_v3_active()) {
                static char s_batch_buf[2048];
                edge_telemetry_record_t batch_recs[CONFIG_GATEWAY_HISTORY_BATCH_SIZE];
                size_t batch_cnt = 0;
                esp_err_t berr = edge_cache_peek_batch(batch_recs, CONFIG_GATEWAY_HISTORY_BATCH_SIZE, &batch_cnt);
                if (berr == ESP_OK && batch_cnt > 0) {
                    const char *payload_ptr = NULL;
                    if (CONFIG_GATEWAY_HISTORY_BATCH_SIZE == 1 || batch_cnt == 1) {
                        int n = format_telemetry_json(&batch_recs[0], cached_buf, sizeof(cached_buf));
                        if (n > 0 && (size_t)n < sizeof(cached_buf)) {
                            payload_ptr = cached_buf;
                        }
                    } else {
                        size_t pos = 0;
                        s_batch_buf[pos++] = '[';
                        for (size_t i = 0; i < batch_cnt; i++) {
                            if (i > 0 && pos + 2 < sizeof(s_batch_buf)) {
                                s_batch_buf[pos++] = ',';
                            }
                            int n = format_telemetry_json(&batch_recs[i],
                                                          s_batch_buf + pos,
                                                          sizeof(s_batch_buf) - pos - 2);
                            if (n <= 0 || pos + (size_t)n + 2 >= sizeof(s_batch_buf)) {
                                batch_cnt = i;
                                break;
                            }
                            pos += (size_t)n;
                        }
                        if (batch_cnt > 0) {
                            s_batch_buf[pos++] = ']';
                            s_batch_buf[pos]   = '\0';
                            payload_ptr = s_batch_buf;
                        }
                    }

                    if (payload_ptr && batch_cnt > 0) {
                        esp_err_t pub_err = net_mqtt_publish_qos1_sync(
                            CONFIG_GATEWAY_MQTT_HISTORY_TOPIC, payload_ptr,
                            CONFIG_GATEWAY_MQTT_PUBACK_TIMEOUT_MS);
                        if (pub_err == ESP_OK) {
                            (void)edge_cache_ack_n(batch_cnt);
                            s_mqtt_pub_cnt += (uint32_t)batch_cnt;
                            drained = (int)batch_cnt;
                        } else {
                            ESP_LOGW(TAG, "[Core %d] Backfill PUBACK failed (%s), keeping %u record(s) in Flash",
                                     xPortGetCoreID(), esp_err_to_name(pub_err), (unsigned)batch_cnt);
                        }
                    }
                }
            } else {
                while (edge_cache_has_data() && drained < 5) {
                    size_t clen = 0;
                    esp_err_t err = edge_cache_peek(cached_buf, sizeof(cached_buf), &clen);
                    if (err == ESP_OK) {
                        esp_err_t pub_err = net_mqtt_publish_qos1_sync(
                            CONFIG_GATEWAY_MQTT_HISTORY_TOPIC, cached_buf,
                            CONFIG_GATEWAY_MQTT_PUBACK_TIMEOUT_MS);
                        if (pub_err == ESP_OK) {
                            edge_cache_ack();
                            s_mqtt_pub_cnt++;
                            drained++;
                        } else {
                            ESP_LOGW(TAG, "[Core %d] Backfill PUBACK failed (%s), keeping record in Flash",
                                     xPortGetCoreID(), esp_err_to_name(pub_err));
                            break;
                        }
                    } else if (err == ESP_ERR_NOT_FOUND) {
                        break;
                    }
                    esp_task_wdt_reset();
                    vTaskDelay(pdMS_TO_TICKS(10));
                }
            }

            if (drained > 0) {
                uint32_t remain = edge_cache_pending_count();
                ESP_LOGI(TAG, "[Core %d] History backfill (PUBACK verified): drained=%d, remain=%lu",
                         xPortGetCoreID(), drained, (unsigned long)remain);
                edge_syslog_writef(GW_LOG_INFO, "Backfill +%d (rem %lu)",
                                   drained, (unsigned long)remain);
                ui_dirty = true;
            }
        }

        if (ui_dirty) {
            push_ui_snapshot(&last_ui_telemetry);
        }
    }
}

void app_main(void)
{
    s_boot_time_us = esp_timer_get_time();

    ESP_LOGI(TAG, "==============================================");
    ESP_LOGI(TAG, " ESP32-S3 Industrial Edge Gateway Starting...");
    ESP_LOGI(TAG, "==============================================");

    edge_storage_set_ota_pending_verify(edge_ota_is_pending_verify());
    ESP_ERROR_CHECK(edge_storage_init());
    (void)cmd_auth_init();

    s_reset_reason = esp_reset_reason();
    const char *rst_str = reset_reason_to_str(s_reset_reason);
    ESP_LOGI(TAG, "Reset reason: %s (%d)", rst_str, (int)s_reset_reason);
    edge_syslog_writef(is_abnormal_reset_reason(s_reset_reason) ? GW_LOG_WARN : GW_LOG_INFO,
                       "Reset: %s", rst_str);

    const esp_partition_t *cd_part = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_COREDUMP, NULL);
    if (cd_part) {
        s_coredump_part_found = true;
        ESP_LOGI(TAG, "Coredump partition ready: '%s' @ 0x%lx (%lu KB)",
                 cd_part->label, (unsigned long)cd_part->address,
                 (unsigned long)(cd_part->size / 1024U));
    } else {
        s_coredump_part_found = false;
        ESP_LOGW(TAG, "Coredump partition not found (legacy partition table?) - flash coredump disabled");
        edge_syslog_write(GW_LOG_WARN, "No coredump partition");
    }

    edge_ota_info_t ota_info;
    edge_ota_get_info(&ota_info);
    ESP_LOGI(TAG, "Firmware: v%s | Partition: %s | OTA state: %s | Rollback: %s",
             ota_info.fw_version, ota_info.partition_label,
             ota_info.ota_state_str, ota_info.rollback_available ? "available" : "none");
    edge_syslog_writef(GW_LOG_INFO, "Boot %s v%s (%s)",
                       ota_info.partition_label, ota_info.fw_version, ota_info.ota_state_str);

    ESP_ERROR_CHECK(modbus_rtu_init(UART_NUM_1,
                                    CONFIG_GATEWAY_RS485_TX_PIN,
                                    CONFIG_GATEWAY_RS485_RX_PIN,
                                    CONFIG_GATEWAY_RS485_BAUD));

    gateway_config_t cfg;
    if (edge_config_load(&cfg) == ESP_OK) {
        s_poll_interval_ms = cfg.poll_interval_ms;
        if (cfg.relay_state) {
            (void)modbus_write_single_register(RELAY_SLAVE_ADDR, RELAY_REG_ADDR, 1);
        }
        edge_syslog_writef(GW_LOG_INFO, "CFG: %lums relay=%d",
                           (unsigned long)s_poll_interval_ms,
                           modbus_get_relay_state() ? 1 : 0);
    }

#if !CONFIG_GATEWAY_UI_ENABLE && (CONFIG_GATEWAY_SIM_OFFLINE_SW_PIN >= 0)
    gpio_config_t sw_cfg = {
        .pin_bit_mask = (1ULL << CONFIG_GATEWAY_SIM_OFFLINE_SW_PIN),
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&sw_cfg));
#endif

    s_live_queue = xQueueCreate(1, sizeof(telemetry_record_t));
    configASSERT(s_live_queue != NULL);

    s_history_queue = xQueueCreate(16, sizeof(telemetry_record_t));
    configASSERT(s_history_queue != NULL);

    s_cmd_queue = xQueueCreate(4, sizeof(mqtt_cmd_msg_t));
    configASSERT(s_cmd_queue != NULL);

    ESP_ERROR_CHECK(net_mqtt_set_cmd_handler(CONFIG_GATEWAY_MQTT_CMD_TOPIC, on_mqtt_cmd));

    ESP_ERROR_CHECK(net_mqtt_start(CONFIG_GATEWAY_WIFI_SSID,
                                   CONFIG_GATEWAY_WIFI_PASSWORD,
                                   CONFIG_GATEWAY_MQTT_URI,
                                   CONFIG_GATEWAY_MQTT_CLIENT_ID));

#if CONFIG_GATEWAY_UI_ENABLE
    ESP_ERROR_CHECK(gateway_ui_init());
#endif

    xTaskCreatePinnedToCore(sensor_poll_task, "sensor_poll", 4096, NULL, 5, &s_sensor_task_handle, 1);
    xTaskCreatePinnedToCore(mqtt_live_task,   "mqtt_live",   3584, NULL, 4, &s_mqtt_live_task_handle, 0);
    xTaskCreatePinnedToCore(mqtt_upload_task, "mqtt_upload", 5120, NULL, 4, &s_mqtt_upload_task_handle, 0);

    ESP_LOGI(TAG, "All gateway tasks started (Core 1: sensor/UI, Core 0: Wi-Fi/MQTT live+history/Flash)");
}
