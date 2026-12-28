#include "prov_txn.h"

#include <stdio.h>
#include <string.h>

void prov_txn_init(prov_txn_t *txn)
{
    if (!txn) {
        return;
    }
    memset(txn, 0, sizeof(*txn));
    txn->state       = PROV_STATE_IDLE;
    txn->last_result = PROV_RESULT_NONE;
    txn->last_err    = PROV_ERR_NONE;
}

const char *prov_txn_state_to_str(prov_txn_state_t state)
{
    switch (state) {
    case PROV_STATE_IDLE:             return "IDLE";
    case PROV_STATE_VALIDATING:       return "VALIDATING";
    case PROV_STATE_TRIAL_CONNECTING: return "TRIAL_CONNECTING";
    case PROV_STATE_MQTT_VERIFIED:    return "MQTT_VERIFIED";
    case PROV_STATE_COMMIT:           return "COMMIT";
    case PROV_STATE_FORCE_COMMIT:     return "FORCE_COMMIT";
    case PROV_STATE_ROLLBACK:         return "ROLLBACK";
    case PROV_STATE_RECOVERING:       return "RECOVERING";
    default:                          return "UNKNOWN";
    }
}

const char *prov_txn_err_to_str(prov_err_t err)
{
    switch (err) {
    case PROV_ERR_NONE:                     return "NONE";
    case PROV_ERR_INVALID_JSON:             return "INVALID_JSON";
    case PROV_ERR_INVALID_FIELD:            return "INVALID_FIELD";
    case PROV_ERR_INVALID_SSID:             return "INVALID_SSID";
    case PROV_ERR_INVALID_PASSWORD:         return "INVALID_PASSWORD";
    case PROV_ERR_INVALID_URI:              return "INVALID_URI";
    case PROV_ERR_WINDOW_REQUIRED:          return "WINDOW_REQUIRED";
    case PROV_ERR_PHYSICAL_WINDOW_REQUIRED: return "PHYSICAL_WINDOW_REQUIRED";
    case PROV_ERR_PROV_BUSY:                return "PROV_BUSY";
    case PROV_ERR_OTA_PENDING_VERIFY:       return "OTA_PENDING_VERIFY";
    case PROV_ERR_OTA_IN_PROGRESS:          return "OTA_IN_PROGRESS";
    case PROV_ERR_SIM_OFFLINE:              return "SIM_OFFLINE";
    case PROV_ERR_WIFI_AUTH_FAILED:         return "WIFI_AUTH_FAILED";
    case PROV_ERR_WIFI_NO_AP_FOUND:         return "WIFI_NO_AP_FOUND";
    case PROV_ERR_WIFI_CONNECT_TIMEOUT:     return "WIFI_CONNECT_TIMEOUT";
    case PROV_ERR_DHCP_TIMEOUT:             return "DHCP_TIMEOUT";
    case PROV_ERR_MQTT_DNS_FAILED:          return "MQTT_DNS_FAILED";
    case PROV_ERR_MQTT_CONNECT_TIMEOUT:     return "MQTT_CONNECT_TIMEOUT";
    case PROV_ERR_MQTT_TLS_FAILED:          return "MQTT_TLS_FAILED";
    case PROV_ERR_MQTT_AUTH_FAILED:         return "MQTT_AUTH_FAILED";
    case PROV_ERR_NVS_COMMIT_FAILED:        return "NVS_COMMIT_FAILED";
    default:                                return "UNKNOWN";
    }
}

const char *prov_txn_result_to_str(prov_result_t res)
{
    switch (res) {
    case PROV_RESULT_NONE:             return "IDLE";
    case PROV_RESULT_IN_PROGRESS:      return "IN_PROGRESS";
    case PROV_RESULT_APPLIED:          return "APPLIED";
    case PROV_RESULT_SAVED_UNVERIFIED: return "SAVED_UNVERIFIED";
    case PROV_RESULT_FAILED:           return "FAILED";
    default:                           return "UNKNOWN";
    }
}

prov_err_t prov_txn_err_from_parse(ble_prov_parse_err_t parse_err)
{
    switch (parse_err) {
    case BLE_PROV_PARSE_OK:               return PROV_ERR_NONE;
    case BLE_PROV_PARSE_INVALID_JSON:     return PROV_ERR_INVALID_JSON;
    case BLE_PROV_PARSE_INVALID_FIELD:    return PROV_ERR_INVALID_FIELD;
    case BLE_PROV_PARSE_INVALID_SSID:     return PROV_ERR_INVALID_SSID;
    case BLE_PROV_PARSE_INVALID_PASSWORD: return PROV_ERR_INVALID_PASSWORD;
    case BLE_PROV_PARSE_INVALID_URI:      return PROV_ERR_INVALID_URI;
    default:                              return PROV_ERR_INVALID_FIELD;
    }
}

static void merge_target_config(prov_net_snapshot_t *dst,
                                const prov_net_snapshot_t *old_snap,
                                const ble_prov_req_t *req)
{
    memset(dst, 0, sizeof(*dst));
    if (old_snap) {
        *dst = *old_snap;
    }
    if (req->has_wifi) {
        dst->has_wifi = true;
        memcpy(dst->ssid, req->ssid, sizeof(dst->ssid));
        memcpy(dst->pass, req->pass, sizeof(dst->pass));
    }
    if (req->has_mqtt) {
        bool uri_changed = (!dst->has_mqtt || strcmp(dst->mqtt_uri, req->mqtt_uri) != 0);
        dst->has_mqtt = true;
        memcpy(dst->mqtt_uri, req->mqtt_uri, sizeof(dst->mqtt_uri));
        if (req->mqtt_client_id[0] != '\0') {
            memcpy(dst->mqtt_client_id, req->mqtt_client_id, sizeof(dst->mqtt_client_id));
        }
        if (req->has_mqtt_username) {
            memcpy(dst->mqtt_username, req->mqtt_username, sizeof(dst->mqtt_username));
        } else if (uri_changed) {
            memset(dst->mqtt_username, 0, sizeof(dst->mqtt_username));
        }
        if (req->has_mqtt_password) {
            memcpy(dst->mqtt_password, req->mqtt_password, sizeof(dst->mqtt_password));
        } else if (uri_changed) {
            memset(dst->mqtt_password, 0, sizeof(dst->mqtt_password));
        }
    }
}

prov_err_t prov_txn_begin(prov_txn_t *txn,
                          const ble_prov_req_t *req,
                          const prov_precond_t *precond,
                          const prov_net_snapshot_t *old_snapshot,
                          uint64_t now_ms)
{
    if (!txn || !req || !precond || !old_snapshot) {
        return PROV_ERR_INVALID_FIELD;
    }

    /* Non-IDLE rejects re-entry without disturbing the running transaction */
    if (txn->state != PROV_STATE_IDLE) {
        return PROV_ERR_PROV_BUSY;
    }

    txn->state = PROV_STATE_VALIDATING;
    prov_err_t reject_err = PROV_ERR_NONE;

    if (precond->ota_pending_verify) {
        reject_err = PROV_ERR_OTA_PENDING_VERIFY;
    } else if (precond->ota_in_progress) {
        reject_err = PROV_ERR_OTA_IN_PROGRESS;
    } else if (precond->sim_offline) {
        reject_err = PROV_ERR_SIM_OFFLINE;
    } else if (precond->window_type == PROV_WINDOW_NONE) {
        reject_err = PROV_ERR_WINDOW_REQUIRED;
    } else if (req->force_save && precond->window_type != PROV_WINDOW_PHYSICAL) {
        reject_err = PROV_ERR_PHYSICAL_WINDOW_REQUIRED;
    } else if (!req->has_wifi && !req->has_mqtt) {
        reject_err = PROV_ERR_INVALID_FIELD;
    }

    if (reject_err != PROV_ERR_NONE) {
        txn->state                = PROV_STATE_IDLE;
        txn->last_result          = PROV_RESULT_FAILED;
        txn->last_err             = reject_err;
        txn->last_recovered       = false;
        txn->has_recovery_outcome = false;
        return reject_err;
    }

    txn->tx_id++;
    txn->old_cfg = *old_snapshot;
    merge_target_config(&txn->target_cfg, old_snapshot, req);
    txn->fail_err             = PROV_ERR_NONE;
    txn->last_result          = PROV_RESULT_IN_PROGRESS;
    txn->last_err             = PROV_ERR_NONE;
    txn->last_recovered       = false;
    txn->has_recovery_outcome = false;
    txn->phase_start_ms       = now_ms;

    if (req->force_save) {
        txn->state = PROV_STATE_FORCE_COMMIT;
    } else {
        txn->state = PROV_STATE_TRIAL_CONNECTING;
    }
    return PROV_ERR_NONE;
}

prov_action_t prov_txn_on_link_update(prov_txn_t *txn,
                                      const prov_link_diag_t *diag,
                                      uint64_t now_ms,
                                      uint32_t trial_timeout_ms,
                                      uint32_t recover_timeout_ms)
{
    if (!txn || !diag) {
        return PROV_ACTION_NONE;
    }
    if (diag->tx_id != txn->tx_id) {
        return PROV_ACTION_NONE;
    }

    if (txn->state == PROV_STATE_TRIAL_CONNECTING) {
        if (diag->got_ip && diag->mqtt_connected && diag->suback_received) {
            txn->state = PROV_STATE_MQTT_VERIFIED;
            txn->state = PROV_STATE_COMMIT;
            return PROV_ACTION_COMMIT_NVS;
        }
        if (diag->link_err != PROV_ERR_NONE) {
            txn->fail_err = diag->link_err;
            txn->state    = PROV_STATE_ROLLBACK;
            return PROV_ACTION_START_ROLLBACK;
        }
        if (now_ms >= txn->phase_start_ms &&
            (now_ms - txn->phase_start_ms) >= (uint64_t)trial_timeout_ms) {
            if (diag->got_ip) {
                txn->fail_err = PROV_ERR_MQTT_CONNECT_TIMEOUT;
            } else if (diag->wifi_associated) {
                txn->fail_err = PROV_ERR_DHCP_TIMEOUT;
            } else {
                txn->fail_err = PROV_ERR_WIFI_CONNECT_TIMEOUT;
            }
            txn->state = PROV_STATE_ROLLBACK;
            return PROV_ACTION_START_ROLLBACK;
        }
        return PROV_ACTION_NONE;
    }

    if (txn->state == PROV_STATE_RECOVERING) {
        if (diag->got_ip && diag->mqtt_connected && diag->suback_received) {
            txn->state                = PROV_STATE_IDLE;
            txn->last_result          = PROV_RESULT_FAILED;
            txn->last_err             = txn->fail_err;
            txn->last_recovered       = true;
            txn->has_recovery_outcome = true;
            return PROV_ACTION_FINISH_OPEN_GATE;
        }
        if (now_ms >= txn->phase_start_ms &&
            (now_ms - txn->phase_start_ms) >= (uint64_t)recover_timeout_ms) {
            txn->state                = PROV_STATE_IDLE;
            txn->last_result          = PROV_RESULT_FAILED;
            txn->last_err             = txn->fail_err;
            txn->last_recovered       = false;
            txn->has_recovery_outcome = true;
            return PROV_ACTION_FINISH_OPEN_GATE;
        }
    }

    return PROV_ACTION_NONE;
}

prov_action_t prov_txn_on_commit_result(prov_txn_t *txn, bool commit_ok)
{
    if (!txn) {
        return PROV_ACTION_NONE;
    }

    if (txn->state == PROV_STATE_COMMIT) {
        if (commit_ok) {
            txn->state                = PROV_STATE_IDLE;
            txn->last_result          = PROV_RESULT_APPLIED;
            txn->last_err             = PROV_ERR_NONE;
            txn->last_recovered       = false;
            txn->has_recovery_outcome = false;
            return PROV_ACTION_FINISH_OPEN_GATE;
        }
        txn->fail_err = PROV_ERR_NVS_COMMIT_FAILED;
        txn->state    = PROV_STATE_ROLLBACK;
        return PROV_ACTION_START_ROLLBACK;
    }

    if (txn->state == PROV_STATE_FORCE_COMMIT) {
        txn->state                = PROV_STATE_IDLE;
        txn->last_recovered       = false;
        txn->has_recovery_outcome = false;
        if (commit_ok) {
            txn->last_result = PROV_RESULT_SAVED_UNVERIFIED;
            txn->last_err    = PROV_ERR_NONE;
        } else {
            txn->last_result = PROV_RESULT_FAILED;
            txn->last_err    = PROV_ERR_NVS_COMMIT_FAILED;
        }
        return PROV_ACTION_FINISH_OPEN_GATE;
    }

    return PROV_ACTION_NONE;
}

bool prov_txn_start_recovery(prov_txn_t *txn, uint64_t now_ms)
{
    if (!txn || txn->state != PROV_STATE_ROLLBACK) {
        return false;
    }
    txn->tx_id++;
    txn->state          = PROV_STATE_RECOVERING;
    txn->phase_start_ms = now_ms;
    return true;
}

bool prov_txn_is_active(const prov_txn_t *txn)
{
    return txn != NULL && txn->state != PROV_STATE_IDLE;
}

bool prov_txn_format_status_json(const prov_txn_t *txn,
                                 uint16_t att_mtu,
                                 char *out_buf, size_t out_cap,
                                 size_t *out_len,
                                 bool *out_degraded)
{
    if (!txn || !out_buf || out_cap == 0U || !out_len) {
        return false;
    }
    *out_len = 0U;
    if (out_degraded) {
        *out_degraded = false;
    }

    uint16_t eff_mtu = ble_prov_eff_mtu(att_mtu);
    if (eff_mtu == 0U) {
        return false;
    }

    char full_buf[160];
    int n_full = -1;
    if (txn->state != PROV_STATE_IDLE) {
        n_full = snprintf(full_buf, sizeof(full_buf),
                          "{\"tx\":%lu,\"st\":\"%s\"}",
                          (unsigned long)txn->tx_id,
                          prov_txn_state_to_str(txn->state));
    } else if (txn->last_result == PROV_RESULT_FAILED) {
        if (txn->has_recovery_outcome) {
            n_full = snprintf(full_buf, sizeof(full_buf),
                              "{\"tx\":%lu,\"st\":\"FAILED\",\"err\":\"%s\",\"rec\":%s}",
                              (unsigned long)txn->tx_id,
                              prov_txn_err_to_str(txn->last_err),
                              txn->last_recovered ? "true" : "false");
        } else {
            n_full = snprintf(full_buf, sizeof(full_buf),
                              "{\"tx\":%lu,\"st\":\"FAILED\",\"err\":\"%s\"}",
                              (unsigned long)txn->tx_id,
                              prov_txn_err_to_str(txn->last_err));
        }
    } else {
        n_full = snprintf(full_buf, sizeof(full_buf),
                          "{\"tx\":%lu,\"st\":\"%s\"}",
                          (unsigned long)txn->tx_id,
                          prov_txn_result_to_str(txn->last_result));
    }

    if (n_full > 0 &&
        (size_t)n_full < sizeof(full_buf) &&
        (size_t)n_full <= (size_t)eff_mtu &&
        (size_t)n_full < out_cap) {
        memcpy(out_buf, full_buf, (size_t)n_full + 1U);
        *out_len = (size_t)n_full;
        if (out_degraded) {
            *out_degraded = false;
        }
        return true;
    }

    /* Low-MTU fallback (ATT MTU 23B -> eff_mtu 20B): compact valid JSON (<=15B), never truncated */
    char compact_buf[32];
    unsigned code_s = (txn->state != PROV_STATE_IDLE)
                          ? (unsigned)txn->state
                          : (unsigned)(10U + (unsigned)txn->last_result);
    int n_compact = snprintf(compact_buf, sizeof(compact_buf),
                             "{\"s\":%u,\"e\":%u}",
                             code_s,
                             (unsigned)txn->last_err);
    if (n_compact <= 0 ||
        (size_t)n_compact >= sizeof(compact_buf) ||
        (size_t)n_compact > (size_t)eff_mtu ||
        (size_t)n_compact >= out_cap) {
        return false;
    }

    memcpy(out_buf, compact_buf, (size_t)n_compact + 1U);
    *out_len = (size_t)n_compact;
    if (out_degraded) {
        *out_degraded = true;
    }
    return true;
}
