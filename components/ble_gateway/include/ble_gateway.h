#pragma once

#include "ble_prov_core.h"

#include "esp_err.h"
#include "freertos/FreeRTOS.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BLE_GW_OPS_CMD_MAX_LEN    512U
#define BLE_GW_OPS_RESULT_MAX_LEN 1024U
#define BLE_GW_PROV_STATUS_MAX_LEN 240U
#define BLE_GW_OPS_ACK_MAX_LEN    240U
#define BLE_GW_PREFERRED_MTU      247U

typedef enum {
    BLE_WINDOW_NONE = 0,
    BLE_WINDOW_REMOTE = 1,
    BLE_WINDOW_PHYSICAL = 2,
} ble_window_type_t;

/**
 * @brief Callback invoked when an authenticated client writes a valid provisioning request.
 *        Must be non-blocking (enqueue to prov_worker). Return ESP_ERR_NO_MEM when queue is full.
 */
typedef esp_err_t (*ble_prov_submit_cb_t)(const ble_prov_req_t *req,
                                          uint16_t conn_handle,
                                          uint32_t conn_gen,
                                          ble_window_type_t window_type,
                                          void *ctx);

/**
 * @brief Callback invoked when an authenticated client writes an Ops Command JSON payload.
 *        Must be non-blocking (enqueue to cmd_handler). Return ESP_ERR_NO_MEM when queue is full.
 */
typedef esp_err_t (*ble_ops_cmd_cb_t)(const char *json,
                                      size_t len,
                                      uint16_t conn_handle,
                                      uint32_t conn_gen,
                                      ble_window_type_t window_type,
                                      void *ctx);

/**
 * @brief Callback invoked to display or clear the one-time 6-digit LE SC Passkey on LCD.
 */
typedef void (*ble_passkey_display_cb_t)(bool show, uint32_t passkey, void *ctx);

typedef struct {
    ble_prov_submit_cb_t     prov_submit_cb;
    ble_ops_cmd_cb_t         ops_cmd_cb;
    ble_passkey_display_cb_t passkey_display_cb;
    void                    *cb_ctx;
    bool                     tls_only_uri;
    uint32_t                 notify_min_ms;
} ble_gateway_config_t;

const char *ble_gateway_window_to_str(ble_window_type_t window_type);

/**
 * @brief Initialize NimBLE LE SC-Only stack, GATT services, and Core 0 ble_tx task.
 *        Checks internal largest free block against CONFIG_GATEWAY_BLE_MIN_INTERNAL_BLOCK_KB;
 *        skips BLE gracefully without aborting when memory is insufficient.
 */
esp_err_t ble_gateway_init(const ble_gateway_config_t *cfg);

/**
 * @brief Open or upgrade a maintenance/advertising window.
 *        REMOTE can be upgraded to PHYSICAL; PHYSICAL is never downgraded to REMOTE.
 *        Pass timeout_s == 0 to use CONFIG_GATEWAY_BLE_ADV_TIMEOUT_S.
 */
esp_err_t ble_gateway_open_window(ble_window_type_t type, uint32_t timeout_s);

/**
 * @brief Close the active maintenance window (stops advertising & new pairing; keeps active conn).
 */
esp_err_t ble_gateway_close_window(void);

/**
 * @brief Erase all NimBLE bonds and terminate active connection (caller enforces PHYSICAL window).
 */
esp_err_t ble_gateway_unpair_all(void);

bool ble_gateway_is_enabled(void);
bool ble_gateway_is_connected(void);
bool ble_gateway_is_advertising(void);
ble_window_type_t ble_gateway_get_window(void);
uint16_t ble_gateway_get_att_mtu(uint16_t conn_handle);

/**
 * @brief Thread-safe status update from Core 0 telemetry_service.
 *        Updates Device Status READ cache and schedules coalesced/priority Notify.
 */
esp_err_t ble_gateway_update_status(const ble_status_snapshot_t *snap, bool critical);

/**
 * @brief Thread-safe Prov Status Notify + READ cache update (enqueued to Core 0 ble_tx).
 */
esp_err_t ble_gateway_send_prov_status(uint16_t conn_handle,
                                       uint32_t conn_gen,
                                       const char *json,
                                       size_t len);

/**
 * @brief Thread-safe Ops Ack Notify (+ optional Ops Result Long Read cache <= 1KB).
 *        Enqueued to Core 0 ble_tx; caller must NEVER invoke NimBLE APIs directly.
 */
esp_err_t ble_gateway_send_ops_ack(uint16_t conn_handle,
                                   uint32_t conn_gen,
                                   const char *ack_json,
                                   size_t ack_len,
                                   const char *result_json,
                                   size_t result_len);

/**
 * @brief Wait for the most recent Ops Ack Notify TX completion (BLE_GAP_EVENT_NOTIFY_TX).
 */
esp_err_t ble_gateway_wait_notify_tx(uint32_t timeout_ms);

/**
 * @brief Return Core 0 ble_tx task stack high-water mark (0 when disabled).
 */
UBaseType_t ble_gateway_get_tx_task_hwm(void);

#ifdef __cplusplus
}
#endif
