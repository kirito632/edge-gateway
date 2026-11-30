#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"
#include "modbus_rtu.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    gateway_telemetry_t telemetry;
    uint32_t            mqtt_pub_cnt;
    uint32_t            cache_pending;
    uint32_t            cache_drained;
    bool                wifi_connected;
    bool                mqtt_connected;
    bool                sim_offline;
} gateway_ui_state_t;

/**
 * @brief Initialize ILI9341 SPI panel, esp_lvgl_port, LVGL screens, GPIO buttons, and sleep timer.
 */
esp_err_t gateway_ui_init(void);

/**
 * @brief Thread-safe update of the latest telemetry and gateway status snapshot for the UI.
 */
void gateway_ui_update_state(const gateway_ui_state_t *state);

/**
 * @brief Programmatically wake the screen and reset the idle sleep timer.
 */
void gateway_ui_wake(void);

/**
 * @brief Return remaining stack high-water mark (in bytes) of the UI control task, or 0 if not running.
 */
uint32_t gateway_ui_get_ctrl_stack_hwm_bytes(void);

#ifdef __cplusplus
}
#endif
