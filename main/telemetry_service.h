#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "ble_prov_core.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Periodic hook invoked by Core 0 mqtt_upload_task to drive OTA self-test checks.
 */
typedef void (*telemetry_self_test_hook_t)(void);

/**
 * @brief Create live/history telemetry queues and set initial poll interval.
 */
esp_err_t telemetry_service_init(uint32_t initial_poll_interval_ms,
                                 telemetry_self_test_hook_t self_test_hook);

/**
 * @brief Spawn Core 1 sensor_poll and Core 0 mqtt_live / mqtt_upload tasks.
 */
esp_err_t telemetry_service_start(void);

uint32_t telemetry_service_get_poll_interval_ms(void);
void telemetry_service_set_poll_interval_ms(uint32_t ms);

bool telemetry_service_is_sensor_alive(void);
bool telemetry_service_is_mqtt_live_alive(void);
bool telemetry_service_is_mqtt_upload_alive(void);

uint32_t telemetry_service_get_sensor_stack_hwm_bytes(void);
uint32_t telemetry_service_get_mqtt_live_stack_hwm_bytes(void);
uint32_t telemetry_service_get_mqtt_upload_stack_hwm_bytes(void);

/**
 * @brief UI button callback to toggle simulated offline state on net_mqtt.
 */
bool telemetry_service_ui_toggle_sim_offline(void);

/**
 * @brief Decoupled Core 0 callback invoked to push periodic/critical BLE status snapshots.
 */
typedef esp_err_t (*telemetry_ble_status_cb_t)(const ble_status_snapshot_t *snap, bool critical);

/**
 * @brief Register the non-blocking Core 0 BLE status push callback (e.g. ble_gateway_update_status).
 */
void telemetry_service_set_ble_status_cb(telemetry_ble_status_cb_t cb);

#ifdef __cplusplus
}
#endif
