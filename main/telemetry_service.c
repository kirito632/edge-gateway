#include "telemetry_service.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_task_wdt.h"
#include "driver/gpio.h"
#include "sdkconfig.h"

#include "ble_gateway.h"
#include "modbus_rtu.h"
#include "edge_ota.h"
#include "edge_storage.h"
#include "net_mqtt.h"
#include "gateway_ui.h"
#include "prov_worker.h"

static const char *TAG = "telemetry_svc";

#define HISTORY_QUEUE_DEPTH 64U

typedef edge_telemetry_record_t telemetry_record_t;

static QueueHandle_t              s_live_queue              = NULL;
static QueueHandle_t              s_history_queue           = NULL;
static uint32_t                   s_telemetry_seq           = 0;
static _Atomic uint32_t           s_mqtt_pub_cnt            = 0;
static volatile uint32_t          s_cache_drop_cnt          = 0;
static volatile uint32_t          s_poll_interval_ms        = GW_CFG_POLL_INTERVAL_DEFAULT_MS;
static volatile bool              s_sensor_task_alive       = false;
static volatile bool              s_mqtt_task_alive         = false;
static volatile bool              s_live_task_alive         = false;
static TaskHandle_t               s_sensor_task_handle      = NULL;
static TaskHandle_t               s_mqtt_live_task_handle   = NULL;
static TaskHandle_t               s_mqtt_upload_task_handle = NULL;
static telemetry_self_test_hook_t s_self_test_hook          = NULL;
static telemetry_ble_status_cb_t  s_ble_status_cb           = NULL;

typedef struct {
    bool initialized;
    bool wifi_connected;
    bool mqtt_connected;
    bool relay_state;
    char ota_state[16];
} ble_crit_track_t;

static const char *current_ota_state_str(void)
{
    edge_ota_state_t st = edge_ota_get_state();
    if (st == EDGE_OTA_STATE_RUNNING) {
        return "RUNNING";
    }
    if (st == EDGE_OTA_STATE_REBOOTING) {
        return "REBOOTING";
    }
    if (edge_ota_is_pending_verify()) {
        return "PENDING_VERIFY";
    }
    return "IDLE";
}

static void push_ble_status_snapshot(const gateway_telemetry_t *t,
                                     bool periodic_dirty,
                                     ble_crit_track_t *track)
{
    telemetry_ble_status_cb_t cb = s_ble_status_cb;
    if (!cb || !t || !track) {
        return;
    }

    bool wifi_ok  = net_mqtt_is_wifi_connected();
    bool mqtt_ok  = net_mqtt_is_connected();
    bool relay_on = modbus_get_relay_state();
    const char *ota_str = current_ota_state_str();

    bool critical = false;
    if (track->initialized) {
        if (wifi_ok != track->wifi_connected ||
            mqtt_ok != track->mqtt_connected ||
            relay_on != track->relay_state ||
            strcmp(ota_str, track->ota_state) != 0) {
            critical = true;
        }
    }

    if (!critical && !periodic_dirty) {
        return;
    }

    ble_status_snapshot_t snap;
    memset(&snap, 0, sizeof(snap));
    snap.wifi_connected     = wifi_ok;
    snap.mqtt_connected     = mqtt_ok;
    snap.relay_state        = relay_on;
    snap.quality_mask       = t->quality_mask;
    snap.temperature        = t->temperature;
    snap.humidity           = t->humidity;
    snap.light_lux          = (t->light_lux > 0.0f) ? (uint32_t)t->light_lux : 0U;
    snap.cache_pending      = edge_cache_pending_count();
    snap.internal_free_heap = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    strncpy(snap.ota_state, ota_str, sizeof(snap.ota_state) - 1U);

    (void)cb(&snap, critical);

    track->initialized    = true;
    track->wifi_connected = wifi_ok;
    track->mqtt_connected = mqtt_ok;
    track->relay_state    = relay_on;
    strncpy(track->ota_state, ota_str, sizeof(track->ota_state) - 1U);
    track->ota_state[sizeof(track->ota_state) - 1U] = '\0';
}

static uint32_t task_stack_hwm_bytes(TaskHandle_t handle)
{
    if (!handle) {
        return 0;
    }
    return (uint32_t)(uxTaskGetStackHighWaterMark(handle) * sizeof(StackType_t));
}

static int format_telemetry_json(const telemetry_record_t *rec,
                                 bool include_epoch,
                                 char *buf,
                                 size_t buf_size)
{
    if (include_epoch && net_mqtt_is_time_synced()) {
        int64_t epoch_s = net_mqtt_get_epoch_sec();
        return snprintf(buf, buf_size,
                        "{\"boot\":%lu,\"seq\":%lu,\"temp\":%.1f,\"humi\":%.1f,\"light\":%.0f,"
                        "\"relay\":%d,\"ts\":%lu,\"q\":%u,\"epoch\":%lld}",
                        (unsigned long)rec->boot_id,
                        (unsigned long)rec->seq,
                        rec->temperature,
                        rec->humidity,
                        rec->light_lux,
                        rec->relay_state ? 1 : 0,
                        (unsigned long)rec->timestamp_ms,
                        (unsigned)rec->quality_mask,
                        (long long)epoch_s);
    }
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

static void push_ui_snapshot(const gateway_telemetry_t *t)
{
#if CONFIG_GATEWAY_UI_ENABLE
    gateway_ui_state_t st = {
        .telemetry      = *t,
        .mqtt_pub_cnt   = atomic_load_explicit(&s_mqtt_pub_cnt, memory_order_relaxed),
        .cache_pending  = edge_cache_pending_count(),
        .cache_drained  = edge_cache_total_drained(),
        .wifi_connected = net_mqtt_is_wifi_connected(),
        .mqtt_connected = net_mqtt_is_connected(),
        .sim_offline    = net_mqtt_is_sim_offline(),
        .ble_window     = (uint8_t)ble_gateway_get_window(),
        .ble_connected  = ble_gateway_is_connected(),
        .prov_active    = prov_worker_is_active(),
    };
    net_mqtt_get_ip_str(st.ip_str, sizeof(st.ip_str));
    gateway_ui_update_state(&st);
#else
    (void)t;
#endif
}

static void sensor_poll_task(void *arg)
{
    (void)arg;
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
    (void)arg;
    ESP_ERROR_CHECK(esp_task_wdt_add(NULL));
    ESP_LOGI(TAG, "mqtt_live_task started on Core %d", xPortGetCoreID());

    telemetry_record_t rec = {0};
    char json_buf[160];

    while (1) {
        esp_task_wdt_reset();
        s_live_task_alive = true;

        if (xQueueReceive(s_live_queue, &rec, pdMS_TO_TICKS(200)) == pdTRUE) {
            if (!net_mqtt_is_connected()) {
                continue;
            }
            int len = format_telemetry_json(&rec, true, json_buf, sizeof(json_buf));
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
    (void)arg;
    ESP_ERROR_CHECK(esp_task_wdt_add(NULL));
    ESP_LOGI(TAG, "mqtt_upload_task started on Core %d", xPortGetCoreID());

    telemetry_record_t rec = {0};
    gateway_telemetry_t last_ui_telemetry = {0};
    ble_crit_track_t ble_track = {0};
    char json_buf[160];
    char cached_buf[128];
    bool was_offline_caching = false;
    uint8_t last_ui_ble_window = 0xFFU;
    bool    last_ui_ble_conn   = false;
    bool    last_ui_prov_act   = false;

    while (1) {
        esp_task_wdt_reset();
        s_mqtt_task_alive = true;
        if (s_self_test_hook) {
            s_self_test_hook();
        }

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
            last_ui_telemetry.quality_mask = rec.quality_mask;
            ui_dirty = true;

            int len = format_telemetry_json(&rec, true, json_buf, sizeof(json_buf));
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
                    uint32_t pub_cnt = atomic_fetch_add_explicit(&s_mqtt_pub_cnt, 1U, memory_order_relaxed) + 1U;
                    ESP_LOGI(TAG, "[Core %d] History MQTT PUBACK OK (#%lu): %s",
                             xPortGetCoreID(), (unsigned long)pub_cnt, json_buf);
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
                esp_task_wdt_reset();
                /* Yield back to outer loop after at most 1 sync publish so ota_self_test & UI never starve */
                break;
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
                        int n = format_telemetry_json(&batch_recs[0], false, cached_buf, sizeof(cached_buf));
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
                                                          false,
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
                            atomic_fetch_add_explicit(&s_mqtt_pub_cnt, (uint32_t)batch_cnt, memory_order_relaxed);
                            drained = (int)batch_cnt;
                        } else {
                            ESP_LOGW(TAG, "[Core %d] Backfill PUBACK failed (%s), keeping %u record(s) in Flash",
                                     xPortGetCoreID(), esp_err_to_name(pub_err), (unsigned)batch_cnt);
                        }
                    }
                }
            } else {
                /* Legacy v2 compat: drain at most 1 PUBACK per outer loop to avoid starving queue/UI/OTA tick */
                if (edge_cache_has_data()) {
                    size_t clen = 0;
                    esp_err_t err = edge_cache_peek(cached_buf, sizeof(cached_buf), &clen);
                    if (err == ESP_OK) {
                        esp_err_t pub_err = net_mqtt_publish_qos1_sync(
                            CONFIG_GATEWAY_MQTT_HISTORY_TOPIC, cached_buf,
                            CONFIG_GATEWAY_MQTT_PUBACK_TIMEOUT_MS);
                        if (pub_err == ESP_OK) {
                            edge_cache_ack();
                            atomic_fetch_add_explicit(&s_mqtt_pub_cnt, 1U, memory_order_relaxed);
                            drained++;
                        } else {
                            ESP_LOGW(TAG, "[Core %d] Backfill PUBACK failed (%s), keeping record in Flash",
                                     xPortGetCoreID(), esp_err_to_name(pub_err));
                        }
                    }
                    esp_task_wdt_reset();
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

        /* Immediate UI refresh (<250ms) when BLE window, connection, or provisioning state transitions */
        uint8_t cur_ble_win  = (uint8_t)ble_gateway_get_window();
        bool    cur_ble_conn = ble_gateway_is_connected();
        bool    cur_prov_act = prov_worker_is_active();
        if (cur_ble_win != last_ui_ble_window ||
            cur_ble_conn != last_ui_ble_conn ||
            cur_prov_act != last_ui_prov_act) {
            last_ui_ble_window = cur_ble_win;
            last_ui_ble_conn   = cur_ble_conn;
            last_ui_prov_act   = cur_prov_act;
            ui_dirty           = true;
        }

        if (ui_dirty) {
            push_ui_snapshot(&last_ui_telemetry);
        }
        /* Non-blocking Core 0 BLE status push (coalesced periodic + high-priority transitions) */
        push_ble_status_snapshot(&last_ui_telemetry, ui_dirty, &ble_track);
    }
}

esp_err_t telemetry_service_init(uint32_t initial_poll_interval_ms,
                                 telemetry_self_test_hook_t self_test_hook)
{
    s_poll_interval_ms = initial_poll_interval_ms;
    s_self_test_hook   = self_test_hook;

    if (!s_live_queue) {
        s_live_queue = xQueueCreate(1, sizeof(telemetry_record_t));
        if (!s_live_queue) {
            return ESP_ERR_NO_MEM;
        }
    }
    if (!s_history_queue) {
        s_history_queue = xQueueCreate(HISTORY_QUEUE_DEPTH, sizeof(telemetry_record_t));
        if (!s_history_queue) {
            return ESP_ERR_NO_MEM;
        }
    }
    return ESP_OK;
}

esp_err_t telemetry_service_start(void)
{
    if (!s_live_queue || !s_history_queue) {
        return ESP_ERR_INVALID_STATE;
    }
    if (xTaskCreatePinnedToCore(sensor_poll_task, "sensor_poll", 4096, NULL, 5,
                                &s_sensor_task_handle, 1) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreatePinnedToCore(mqtt_live_task, "mqtt_live", 3584, NULL, 4,
                                &s_mqtt_live_task_handle, 0) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreatePinnedToCore(mqtt_upload_task, "mqtt_upload", 5120, NULL, 4,
                                &s_mqtt_upload_task_handle, 0) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

uint32_t telemetry_service_get_poll_interval_ms(void)
{
    return s_poll_interval_ms;
}

void telemetry_service_set_poll_interval_ms(uint32_t ms)
{
    s_poll_interval_ms = ms;
}

bool telemetry_service_is_sensor_alive(void)
{
    return s_sensor_task_alive;
}

bool telemetry_service_is_mqtt_live_alive(void)
{
    return s_live_task_alive;
}

bool telemetry_service_is_mqtt_upload_alive(void)
{
    return s_mqtt_task_alive;
}

uint32_t telemetry_service_get_sensor_stack_hwm_bytes(void)
{
    return task_stack_hwm_bytes(s_sensor_task_handle);
}

uint32_t telemetry_service_get_mqtt_live_stack_hwm_bytes(void)
{
    return task_stack_hwm_bytes(s_mqtt_live_task_handle);
}

uint32_t telemetry_service_get_mqtt_upload_stack_hwm_bytes(void)
{
    return task_stack_hwm_bytes(s_mqtt_upload_task_handle);
}

bool telemetry_service_ui_toggle_sim_offline(void)
{
    bool next_offline = !net_mqtt_is_sim_offline();
    net_mqtt_set_sim_offline(next_offline);
    return next_offline;
}

void telemetry_service_set_ble_status_cb(telemetry_ble_status_cb_t cb)
{
    s_ble_status_cb = cb;
}
