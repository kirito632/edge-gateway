#include "ota_self_test.h"

#include "esp_log.h"
#include "esp_timer.h"
#include "cJSON.h"
#include "sdkconfig.h"

#include "edge_ota.h"
#include "edge_storage.h"
#include "net_mqtt.h"

static const char *TAG = "ota_self_test";

static ota_self_test_ctx_t s_ctx                = {0};
static bool                s_ota_self_test_done = false;

esp_err_t ota_self_test_init(const ota_self_test_ctx_t *ctx)
{
    if (!ctx) {
        return ESP_ERR_INVALID_ARG;
    }
    s_ctx                = *ctx;
    s_ota_self_test_done = false;
    return ESP_OK;
}

void ota_self_test_on_ota_done(esp_err_t result, const char *new_version,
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
        if (s_ctx.publish_ack) {
            s_ctx.publish_ack(ack_str);
        }
        cJSON_free(ack_str);
    }
    cJSON_Delete(ack);
}

void ota_self_test_tick(void)
{
    if (s_ota_self_test_done) {
        return;
    }
    if (!edge_ota_is_pending_verify()) {
        s_ota_self_test_done = true;
        return;
    }

    bool sensor_alive = s_ctx.is_sensor_alive ? s_ctx.is_sensor_alive() : false;
    bool mqtt_alive   = s_ctx.is_mqtt_upload_alive ? s_ctx.is_mqtt_upload_alive() : false;
    bool live_alive   = s_ctx.is_mqtt_live_alive ? s_ctx.is_mqtt_live_alive() : false;
    bool cmd_alive    = s_ctx.is_cmd_alive ? s_ctx.is_cmd_alive() : false;

    if (sensor_alive && mqtt_alive && live_alive && cmd_alive &&
        net_mqtt_is_wifi_connected() && net_mqtt_is_connected() && net_mqtt_has_broker_ack()) {
        if (edge_ota_confirm_valid() == ESP_OK) {
            edge_storage_set_ota_pending_verify(false);
            s_ota_self_test_done = true;
        }
        return;
    }

    int64_t elapsed_us = esp_timer_get_time() - s_ctx.boot_time_us;
    int64_t timeout_us = (int64_t)CONFIG_GATEWAY_OTA_SELF_TEST_TIMEOUT_S * 1000000LL;
    if (elapsed_us >= timeout_us) {
        ESP_LOGE(TAG, "OTA self-test timed out (%ds): sensor=%d mqtt_task=%d live_task=%d cmd_task=%d wifi=%d mqtt=%d broker_ack=%d",
                 CONFIG_GATEWAY_OTA_SELF_TEST_TIMEOUT_S,
                 sensor_alive ? 1 : 0,
                 mqtt_alive ? 1 : 0,
                 live_alive ? 1 : 0,
                 cmd_alive ? 1 : 0,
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
