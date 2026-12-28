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
    uint8_t             ble_window;    /* 0=none, 1=remote, 2=physical */
    bool                ble_connected;
    bool                prov_active;
    char                ip_str[20];
} gateway_ui_state_t;

/**
 * @brief Callback invoked when the user presses the NET button to toggle simulated offline mode.
 *
 * @return The updated simulated-offline state after toggling.
 */
typedef bool (*gateway_ui_toggle_sim_offline_cb_t)(void);

/**
 * @brief Register the callback used to toggle simulated offline mode from the UI NET button.
 */
void gateway_ui_set_toggle_sim_offline_cb(gateway_ui_toggle_sim_offline_cb_t cb);

/**
 * @brief Callback invoked once when the user holds the PAGE button for >= 3 seconds
 *        to open/upgrade the BLE PHYSICAL maintenance window.
 *        Runs on Core 1 ui_ctrl_task and MUST be non-blocking (enqueue to Core 0).
 */
typedef void (*gateway_ui_maint_window_cb_t)(void);

/**
 * @brief Register the decoupled callback for PAGE 3-second hold physical maintenance window.
 */
void gateway_ui_set_maint_window_cb(gateway_ui_maint_window_cb_t cb);

/**
 * @brief Display a one-time 6-digit LE SC Passkey overlay (thread-safe, auto-wakes screen).
 */
void gateway_ui_show_passkey(uint32_t passkey);

/**
 * @brief Clear and hide the Passkey overlay (thread-safe).
 */
void gateway_ui_clear_passkey(void);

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
