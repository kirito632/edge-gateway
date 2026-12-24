#pragma once

#include "ble_prov_core.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    PROV_STATE_IDLE = 0,
    PROV_STATE_VALIDATING,
    PROV_STATE_TRIAL_CONNECTING,
    PROV_STATE_MQTT_VERIFIED,
    PROV_STATE_COMMIT,
    PROV_STATE_FORCE_COMMIT,
    PROV_STATE_ROLLBACK,
    PROV_STATE_RECOVERING,
} prov_txn_state_t;

typedef enum {
    PROV_WINDOW_NONE = 0,
    PROV_WINDOW_REMOTE,
    PROV_WINDOW_PHYSICAL,
} prov_window_type_t;

typedef enum {
    PROV_ERR_NONE = 0,
    /* Validation (ble_prov_core) */
    PROV_ERR_INVALID_JSON,
    PROV_ERR_INVALID_FIELD,
    PROV_ERR_INVALID_SSID,
    PROV_ERR_INVALID_PASSWORD,
    PROV_ERR_INVALID_URI,
    /* Permission / mutual exclusion (prov_txn) */
    PROV_ERR_WINDOW_REQUIRED,
    PROV_ERR_PHYSICAL_WINDOW_REQUIRED,
    PROV_ERR_PROV_BUSY,
    PROV_ERR_OTA_PENDING_VERIFY,
    PROV_ERR_OTA_IN_PROGRESS,
    PROV_ERR_SIM_OFFLINE,
    /* Wi-Fi (net_mqtt) */
    PROV_ERR_WIFI_AUTH_FAILED,
    PROV_ERR_WIFI_NO_AP_FOUND,
    PROV_ERR_WIFI_CONNECT_TIMEOUT,
    PROV_ERR_DHCP_TIMEOUT,
    /* MQTT (net_mqtt) */
    PROV_ERR_MQTT_DNS_FAILED,
    PROV_ERR_MQTT_CONNECT_TIMEOUT,
    PROV_ERR_MQTT_TLS_FAILED,
    PROV_ERR_MQTT_AUTH_FAILED,
    /* Storage (edge_storage) */
    PROV_ERR_NVS_COMMIT_FAILED,
} prov_err_t;

typedef enum {
    PROV_RESULT_NONE = 0,
    PROV_RESULT_IN_PROGRESS,
    PROV_RESULT_APPLIED,
    PROV_RESULT_SAVED_UNVERIFIED,
    PROV_RESULT_FAILED,
} prov_result_t;

typedef enum {
    PROV_ACTION_NONE = 0,
    PROV_ACTION_COMMIT_NVS,
    PROV_ACTION_START_ROLLBACK,
    PROV_ACTION_FINISH_OPEN_GATE,
} prov_action_t;

typedef struct {
    prov_window_type_t window_type;
    bool               ota_pending_verify;
    bool               ota_in_progress;
    bool               sim_offline;
} prov_precond_t;

typedef struct {
    bool has_wifi;
    bool has_mqtt;
    char ssid[BLE_PROV_SSID_MAX_LEN + 1U];
    char pass[BLE_PROV_PASS_MAX_LEN + 1U];
    char mqtt_uri[BLE_PROV_URI_MAX_LEN + 1U];
    char mqtt_client_id[BLE_PROV_CLIENT_ID_MAX_LEN + 1U];
    char mqtt_username[BLE_PROV_MQTT_USER_MAX_LEN + 1U];
    char mqtt_password[BLE_PROV_MQTT_PASS_MAX_LEN + 1U];
} prov_net_snapshot_t;

typedef struct {
    uint32_t   tx_id;
    bool       wifi_associated;
    bool       got_ip;
    bool       mqtt_connected;
    bool       suback_received;
    prov_err_t link_err;
} prov_link_diag_t;

typedef struct {
    prov_txn_state_t    state;
    uint32_t            tx_id;
    uint64_t            phase_start_ms;
    prov_net_snapshot_t old_cfg;
    prov_net_snapshot_t target_cfg;
    prov_err_t          fail_err;
    prov_result_t       last_result;
    prov_err_t          last_err;
    bool                last_recovered;
    bool                has_recovery_outcome;
} prov_txn_t;

void prov_txn_init(prov_txn_t *txn);

const char *prov_txn_state_to_str(prov_txn_state_t state);
const char *prov_txn_err_to_str(prov_err_t err);
const char *prov_txn_result_to_str(prov_result_t res);
prov_err_t  prov_txn_err_from_parse(ble_prov_parse_err_t parse_err);

/**
 * @brief Validate preconditions/window permissions and start a provisioning transaction.
 *
 * Returns PROV_ERR_NONE on acceptance (state transitions to TRIAL_CONNECTING or FORCE_COMMIT).
 * Returns PROV_ERR_PROV_BUSY without modifying active state if a transaction is already in progress.
 */
prov_err_t prov_txn_begin(prov_txn_t *txn,
                          const ble_prov_req_t *req,
                          const prov_precond_t *precond,
                          const prov_net_snapshot_t *old_snapshot,
                          uint64_t now_ms);

/**
 * @brief Feed raw link diagnostics into TRIAL_CONNECTING or RECOVERING state.
 *        Events with diag->tx_id != txn->tx_id are ignored.
 */
prov_action_t prov_txn_on_link_update(prov_txn_t *txn,
                                      const prov_link_diag_t *diag,
                                      uint64_t now_ms,
                                      uint32_t trial_timeout_ms,
                                      uint32_t recover_timeout_ms);

/**
 * @brief Report NVS commit outcome in COMMIT or FORCE_COMMIT state.
 */
prov_action_t prov_txn_on_commit_result(prov_txn_t *txn, bool commit_ok);

/**
 * @brief Transition from ROLLBACK to RECOVERING with a fresh monotonic tx_id.
 */
bool prov_txn_start_recovery(prov_txn_t *txn, uint64_t now_ms);

/**
 * @brief Return true if a provisioning transaction is currently active (state != IDLE).
 */
bool prov_txn_is_active(const prov_txn_t *txn);

/**
 * @brief Serialize Prov Status Notify JSON respecting ATT MTU without silent truncation.
 */
bool prov_txn_format_status_json(const prov_txn_t *txn,
                                 uint16_t att_mtu,
                                 char *out_buf, size_t out_cap,
                                 size_t *out_len,
                                 bool *out_degraded);

#ifdef __cplusplus
}
#endif
