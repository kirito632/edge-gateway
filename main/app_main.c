#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_log.h"
#include "esp_task_wdt.h"
#include "driver/gpio.h"
#include "driver/uart.h"
#include "sdkconfig.h"

#include "modbus_rtu.h"
#include "edge_storage.h"
#include "net_mqtt.h"
#include "gateway_ui.h"

static const char *TAG = "app_main";

static QueueHandle_t s_telemetry_queue = NULL;
static uint32_t      s_mqtt_pub_cnt    = 0;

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
        ESP_LOGI(TAG, "[Core %d] Sample: temp=%.1fC humi=%.1f%% light=%.0flx",
                 xPortGetCoreID(), telemetry.temperature, telemetry.humidity, telemetry.light_lux);
        xQueueOverwrite(s_telemetry_queue, &telemetry);
        push_ui_snapshot(&telemetry);
        vTaskDelay(pdMS_TO_TICKS(1000));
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

#if !CONFIG_GATEWAY_UI_ENABLE && (CONFIG_GATEWAY_SIM_OFFLINE_SW_PIN >= 0)
        /* If UI is disabled, still poll the simulated offline switch here */
        net_mqtt_set_sim_offline(gpio_get_level(CONFIG_GATEWAY_SIM_OFFLINE_SW_PIN) == 0);
#endif

        if (xQueueReceive(s_telemetry_queue, &telemetry, pdMS_TO_TICKS(2000)) == pdTRUE) {
            int len = snprintf(json_buf, sizeof(json_buf),
                               "{\"temp\":%.1f,\"humi\":%.1f,\"light\":%.0f,\"ts\":%lu}",
                               telemetry.temperature, telemetry.humidity,
                               telemetry.light_lux, (unsigned long)telemetry.timestamp_ms);
            if (len <= 0 || (size_t)len >= sizeof(json_buf)) {
                continue;
            }

            if (net_mqtt_is_connected()) {
                was_offline_caching = false;

                /* Drain up to 5 offline cached records per cycle to avoid broker flooding */
                int drained = 0;
                while (edge_cache_has_data() && drained < 5) {
                    size_t clen = 0;
                    esp_err_t err = edge_cache_peek(cached_buf, sizeof(cached_buf), &clen);
                    if (err == ESP_OK) {
                        if (net_mqtt_publish(CONFIG_GATEWAY_MQTT_TOPIC, cached_buf) == ESP_OK) {
                            edge_cache_ack();
                            s_mqtt_pub_cnt++;
                            drained++;
                        } else {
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
                    ESP_LOGI(TAG, "[Core %d] Backfill batch: drained=%d, remain=%lu",
                             xPortGetCoreID(), drained, (unsigned long)remain);
                    edge_syslog_writef(GW_LOG_INFO, "Backfill +%d (rem %lu)",
                                       drained, (unsigned long)remain);
                }

                if (net_mqtt_publish(CONFIG_GATEWAY_MQTT_TOPIC, json_buf) == ESP_OK) {
                    s_mqtt_pub_cnt++;
                    ESP_LOGI(TAG, "[Core %d] MQTT pub OK (#%lu): %s",
                             xPortGetCoreID(), (unsigned long)s_mqtt_pub_cnt, json_buf);
                } else {
                    edge_cache_push(json_buf, (size_t)len);
                    ESP_LOGW(TAG, "[Core %d] MQTT pub failed -> Flash cache (pending=%lu)",
                             xPortGetCoreID(), (unsigned long)edge_cache_pending_count());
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

    ESP_ERROR_CHECK(net_mqtt_start(CONFIG_GATEWAY_WIFI_SSID,
                                   CONFIG_GATEWAY_WIFI_PASSWORD,
                                   CONFIG_GATEWAY_MQTT_URI,
                                   CONFIG_GATEWAY_MQTT_CLIENT_ID));

#if CONFIG_GATEWAY_UI_ENABLE
    ESP_ERROR_CHECK(gateway_ui_init());
#endif

    s_telemetry_queue = xQueueCreate(1, sizeof(gateway_telemetry_t));
    configASSERT(s_telemetry_queue != NULL);

    xTaskCreatePinnedToCore(sensor_poll_task, "sensor_poll", 4096, NULL, 5, NULL, 1);
    xTaskCreatePinnedToCore(mqtt_upload_task, "mqtt_upload", 4096, NULL, 4, NULL, 0);

    ESP_LOGI(TAG, "All gateway tasks started (Core 1: sensor/UI, Core 0: Wi-Fi/MQTT/Flash)");
}
