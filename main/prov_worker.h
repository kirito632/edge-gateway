#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "ble_gateway.h"
#include "esp_err.h"
#include "prov_txn.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize the Core 0 provisioning worker with the active boot network snapshot.
 */
esp_err_t prov_worker_init(const prov_net_snapshot_t *initial_snapshot);

/**
 * @brief Start the Core 0 prov_worker task (only when BLE is enabled).
 */
esp_err_t prov_worker_start(void);

/**
 * @brief Non-blocking BLE Prov Write callback (enqueues request to prov_worker).
 *        Returns ESP_ERR_NO_MEM when the worker queue is full.
 */
esp_err_t prov_worker_submit_from_ble(const ble_prov_req_t *req,
                                      uint16_t conn_handle,
                                      uint32_t conn_gen,
                                      ble_window_type_t window_type,
                                      void *ctx);

/**
 * @brief Non-blocking physical maintenance window trigger (safe to call from Core 1 UI).
 */
void prov_worker_request_physical_window(void);

/**
 * @brief Non-blocking request to erase NVS "gw_net" and reconfigure to compile-time defaults.
 */
esp_err_t prov_worker_request_net_reset(void);

/**
 * @brief Return true if a provisioning transaction is currently active (state != IDLE).
 */
bool prov_worker_is_active(void);

/**
 * @brief Return the current provisioning transaction state string (e.g. "IDLE", "TRIAL_CONNECTING").
 */
const char *prov_worker_get_state_str(void);

/**
 * @brief Return minimum remaining stack bytes of prov_worker task, or 0 if not running.
 */
uint32_t prov_worker_get_stack_hwm_bytes(void);

#ifdef __cplusplus
}
#endif
