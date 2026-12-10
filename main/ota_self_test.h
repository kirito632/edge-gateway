#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Runtime dependencies injected into ota_self_test from app orchestration.
 */
typedef struct {
    int64_t boot_time_us;
    bool (*is_sensor_alive)(void);
    bool (*is_mqtt_live_alive)(void);
    bool (*is_mqtt_upload_alive)(void);
    bool (*is_cmd_alive)(void);
    void (*publish_ack)(const char *ack_json);
} ota_self_test_ctx_t;

/**
 * @brief Initialize OTA self-test state and runtime callbacks.
 */
esp_err_t ota_self_test_init(const ota_self_test_ctx_t *ctx);

/**
 * @brief Periodic self-test tick called from Core 0 mqtt_upload_task.
 *
 * Confirms PENDING_VERIFY firmware once dual-core tasks and Wi-Fi/MQTT/broker-ACK
 * are all healthy, or rolls back after CONFIG_GATEWAY_OTA_SELF_TEST_TIMEOUT_S.
 */
void ota_self_test_tick(void);

/**
 * @brief Completion callback passed to edge_ota_start_async() to emit ota_result ACK.
 */
void ota_self_test_on_ota_done(esp_err_t result, const char *new_version,
                               const char *err_msg, void *user_ctx);

#ifdef __cplusplus
}
#endif
