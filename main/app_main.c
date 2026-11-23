#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_task_wdt.h"
#include "driver/gpio.h"
#include "driver/uart.h"
#include "cJSON.h"
#include "sdkconfig.h"

#include "modbus_rtu.h"
#include "edge_storage.h"
#include "net_mqtt.h"
#include "gateway_ui.h"

static const char *TAG = "app_main";

#define POLL_INTERVAL_MIN_MS  GW_CFG_POLL_INTERVAL_MIN_MS
#define POLL_INTERVAL_MAX_MS  GW_CFG_POLL_INTERVAL_MAX_MS
#define RELAY_SLAVE_ADDR      0x01
#define RELAY_REG_ADDR        0x0010

typedef struct {
    char payload[256];
} mqtt_cmd_msg_t;

static QueueHandle_t    s_telemetry_queue  = NULL;
static QueueHandle_t    s_cmd_queue        = NULL;
static uint32_t         s_mqtt_pub_cnt     = 0;
static volatile uint32_t s_poll_interval_ms = GW_CFG_POLL_INTERVAL_DEFAULT_MS;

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
        ESP_LOGW(TAG, "Command queue full, dropping cmd: %s", msg.payload);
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

static void handle_single_command(const char *payload)
{
    ESP_LOGI(TAG, "[Core %d] Received CMD: %s", xPortGetCoreID(), payload);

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

    bool trigger_reboot = false;

    if (!root || !cJSON_IsObject(root)) {
        cJSON_AddBoolToObject(ack, "ok", false);
        cJSON_AddStringToObject(ack, "err", "invalid_json");
        edge_syslog_write(GW_LOG_WARN, "CMD err: invalid_json");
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
                cJSON_AddBoolToObject(ack, "ok", true);
                cJSON_AddNumberToObject(ack, "interval_ms", (double)s_poll_interval_ms);
                cJSON_AddNumberToObject(ack, "relay", modbus_get_relay_state() ? 1 : 0);
                cJSON_AddNumberToObject(ack, "cache_pending", (double)edge_cache_pending_count());
                cJSON_AddNumberToObject(ack, "cache_drained", (double)edge_cache_total_drained());
                cJSON_AddNumberToObject(ack, "free_heap", (double)esp_get_free_heap_size());
                cJSON_AddNumberToObject(ack, "uptime_s", (double)(esp_timer_get_time() / 1000000ULL));
                edge_syslog_write(GW_LOG_INFO, "CMD: get_status");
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

    char *ack_str = cJSON_PrintUnformatted(ack);
    if (ack_str) {
        publish_cmd_ack(ack_str);
        cJSON_free(ack_str);
    }
    cJSON_Delete(ack);
    if (root) {
        cJSON_Delete(root);
    }

    if (trigger_reboot) {
        ESP_LOGW(TAG, "Rebooting gateway on remote MQTT command...");
        vTaskDelay(pdMS_TO_TICKS(500));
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

    while (1) {
        esp_task_wdt_reset();
        modbus_poll_all(&telemetry);
        ESP_LOGI(TAG, "[Core %d] Sample: temp=%.1fC humi=%.1f%% light=%.0flx relay=%d",
                 xPortGetCoreID(), telemetry.temperature, telemetry.humidity,
                 telemetry.light_lux, modbus_get_relay_state() ? 1 : 0);
        xQueueOverwrite(s_telemetry_queue, &telemetry);
        push_ui_snapshot(&telemetry);

        /* Sleep in <=500ms slices so dynamic interval updates & TWDT resets stay responsive */
        uint32_t elapsed = 0;
        while (elapsed < s_poll_interval_ms) {
            uint32_t remain = s_poll_interval_ms - elapsed;
            uint32_t step   = (remain > 500U) ? 500U : remain;
            vTaskDelay(pdMS_TO_TICKS(step));
            elapsed += step;
            esp_task_wdt_reset();
        }
    }
}

static void mqtt_upload_task(void *arg)
{
    ESP_ERROR_CHECK(esp_task_wdt_add(NULL));
    ESP_LOGI(TAG, "mqtt_upload_task started on Core %d", xPortGetCoreID());

    gateway_telemetry_t telemetry = {0};
    char json_buf[128];
    char cached_buf[128];
    bool was_offline_caching = false;

    while (1) {
        esp_task_wdt_reset();
        process_pending_commands();

#if !CONFIG_GATEWAY_UI_ENABLE && (CONFIG_GATEWAY_SIM_OFFLINE_SW_PIN >= 0)
        /* If UI is disabled, still poll the simulated offline switch here */
        net_mqtt_set_sim_offline(gpio_get_level(CONFIG_GATEWAY_SIM_OFFLINE_SW_PIN) == 0);
#endif

        if (xQueueReceive(s_telemetry_queue, &telemetry, pdMS_TO_TICKS(200)) == pdTRUE) {
            int len = snprintf(json_buf, sizeof(json_buf),
                               "{\"temp\":%.1f,\"humi\":%.1f,\"light\":%.0f,\"relay\":%d,\"ts\":%lu}",
                               telemetry.temperature, telemetry.humidity,
                               telemetry.light_lux, modbus_get_relay_state() ? 1 : 0,
                               (unsigned long)telemetry.timestamp_ms);
            if (len <= 0 || (size_t)len >= sizeof(json_buf)) {
                continue;
            }

            if (net_mqtt_is_connected()) {
                was_offline_caching = false;

                /* Drain up to 5 offline cached records per cycle; only ACK after broker PUBACK */
                int drained = 0;
                while (edge_cache_has_data() && drained < 5) {
                    size_t clen = 0;
                    esp_err_t err = edge_cache_peek(cached_buf, sizeof(cached_buf), &clen);
                    if (err == ESP_OK) {
                        esp_err_t pub_err = net_mqtt_publish_qos1_sync(
                            CONFIG_GATEWAY_MQTT_TOPIC, cached_buf,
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
                    vTaskDelay(pdMS_TO_TICKS(100));
                }

                if (drained > 0) {
                    uint32_t remain = edge_cache_pending_count();
                    ESP_LOGI(TAG, "[Core %d] Backfill batch (PUBACK verified): drained=%d, remain=%lu",
                             xPortGetCoreID(), drained, (unsigned long)remain);
                    edge_syslog_writef(GW_LOG_INFO, "Backfill +%d (rem %lu)",
                                       drained, (unsigned long)remain);
                }

                esp_err_t pub_err = net_mqtt_publish_qos1_sync(
                    CONFIG_GATEWAY_MQTT_TOPIC, json_buf,
                    CONFIG_GATEWAY_MQTT_PUBACK_TIMEOUT_MS);
                if (pub_err == ESP_OK) {
                    s_mqtt_pub_cnt++;
                    ESP_LOGI(TAG, "[Core %d] MQTT PUBACK OK (#%lu): %s",
                             xPortGetCoreID(), (unsigned long)s_mqtt_pub_cnt, json_buf);
                } else {
                    edge_cache_push(json_buf, (size_t)len);
                    ESP_LOGW(TAG, "[Core %d] MQTT PUBACK failed (%s) -> Flash cache (pending=%lu)",
                             xPortGetCoreID(), esp_err_to_name(pub_err),
                             (unsigned long)edge_cache_pending_count());
                }
            } else {
                esp_err_t push_err = edge_cache_push(json_buf, (size_t)len);
                uint32_t pending = edge_cache_pending_count();
                if (push_err == ESP_OK) {
                    ESP_LOGW(TAG, "[Core %d] Offline -> Flash ring cache (pending=%lu): %s",
                             xPortGetCoreID(), (unsigned long)pending, json_buf);
                    if (!was_offline_caching || (pending % 5 == 0)) {
                        edge_syslog_writef(GW_LOG_WARN, "Cache push (cnt=%lu)",
                                           (unsigned long)pending);
                        was_offline_caching = true;
                    }
                } else {
                    ESP_LOGE(TAG, "[Core %d] Flash cache push failed: %s",
                             xPortGetCoreID(), esp_err_to_name(push_err));
                }
            }

            push_ui_snapshot(&telemetry);
        }
    }
}

void app_main(void)
{
    ESP_LOGI(TAG, "==============================================");
    ESP_LOGI(TAG, " ESP32-S3 Industrial Edge Gateway Starting...");
    ESP_LOGI(TAG, "==============================================");

    ESP_ERROR_CHECK(edge_storage_init());
    edge_syslog_write(GW_LOG_INFO, "Gateway boot");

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

    s_telemetry_queue = xQueueCreate(1, sizeof(gateway_telemetry_t));
    configASSERT(s_telemetry_queue != NULL);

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

    xTaskCreatePinnedToCore(sensor_poll_task, "sensor_poll", 4096, NULL, 5, NULL, 1);
    xTaskCreatePinnedToCore(mqtt_upload_task, "mqtt_upload", 5120, NULL, 4, NULL, 0);

    ESP_LOGI(TAG, "All gateway tasks started (Core 1: sensor/UI, Core 0: Wi-Fi/MQTT/Flash)");
}
