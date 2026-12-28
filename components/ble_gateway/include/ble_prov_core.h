#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BLE_PROV_MAX_JSON_LEN      512U
#define BLE_PROV_SSID_MAX_LEN      32U
#define BLE_PROV_PASS_MAX_LEN      64U
#define BLE_PROV_URI_MAX_LEN       127U
#define BLE_PROV_CLIENT_ID_MAX_LEN 63U
#define BLE_PROV_MQTT_USER_MAX_LEN 64U
#define BLE_PROV_MQTT_PASS_MAX_LEN 64U

#define BLE_NOTIFY_MAX_PAYLOAD     240U
#define BLE_NOTIFY_CRIT_QUEUE_CAP  8U

typedef enum {
    BLE_PROV_PARSE_OK = 0,
    BLE_PROV_PARSE_INVALID_JSON,
    BLE_PROV_PARSE_INVALID_FIELD,
    BLE_PROV_PARSE_INVALID_SSID,
    BLE_PROV_PARSE_INVALID_PASSWORD,
    BLE_PROV_PARSE_INVALID_URI,
} ble_prov_parse_err_t;

typedef struct {
    bool has_wifi;
    bool has_mqtt;
    bool has_mqtt_username;
    bool has_mqtt_password;
    bool force_save;
    char ssid[BLE_PROV_SSID_MAX_LEN + 1U];
    char pass[BLE_PROV_PASS_MAX_LEN + 1U];
    char mqtt_uri[BLE_PROV_URI_MAX_LEN + 1U];
    char mqtt_client_id[BLE_PROV_CLIENT_ID_MAX_LEN + 1U];
    char mqtt_username[BLE_PROV_MQTT_USER_MAX_LEN + 1U];
    char mqtt_password[BLE_PROV_MQTT_PASS_MAX_LEN + 1U];
} ble_prov_req_t;

typedef struct {
    bool     wifi_connected;
    bool     mqtt_connected;
    bool     relay_state;
    uint8_t  quality_mask;
    float    temperature;
    float    humidity;
    uint32_t light_lux;
    uint32_t cache_pending;
    uint32_t internal_free_heap;
    char     ota_state[16];
} ble_status_snapshot_t;

typedef struct {
    uint8_t data[BLE_NOTIFY_MAX_PAYLOAD];
    size_t  len;
} ble_notify_item_t;

typedef struct {
    uint32_t          min_interval_ms;
    bool              has_sent_periodic;
    uint64_t          last_periodic_sent_ms;
    bool              periodic_pending;
    ble_notify_item_t periodic_slot;
    ble_notify_item_t crit_ring[BLE_NOTIFY_CRIT_QUEUE_CAP];
    uint8_t           crit_head;
    uint8_t           crit_tail;
    uint8_t           crit_count;
    uint32_t          periodic_coalesced;
    uint32_t          critical_dropped;
} ble_notify_sched_t;

/**
 * @brief Convert a parse error code to its standardized protocol error string.
 */
const char *ble_prov_parse_err_to_str(ble_prov_parse_err_t err);

/**
 * @brief Validate a Wi-Fi SSID (1..32 UTF-8 bytes, no ASCII control characters).
 */
bool ble_prov_validate_ssid(const char *ssid);

/**
 * @brief Validate a Wi-Fi password per WPA rules:
 *        empty (open AP), 8..63 printable ASCII bytes, or 64 hex characters (raw PSK).
 */
bool ble_prov_validate_password(const char *pass);

/**
 * @brief Validate an MQTT broker URI (scheme, non-empty host, optional port 1..65535, < 128B, no whitespace/ctrl).
 */
bool ble_prov_validate_mqtt_uri(const char *uri, bool tls_only);

/**
 * @brief Strictly parse and validate a provisioning JSON payload using cJSON.
 *        Rejects trailing data, duplicate keys, unknown keys, wrong types, and invalid credentials/URIs.
 */
ble_prov_parse_err_t ble_prov_parse_json(const char *json, size_t len,
                                         bool tls_only,
                                         ble_prov_req_t *out_req);

/**
 * @brief Return effective GATT Notify payload capacity (att_mtu - 3), or 0 if att_mtu <= 3.
 */
uint16_t ble_prov_eff_mtu(uint16_t att_mtu);

/**
 * @brief Format a Device Status Notify payload respecting actual ATT MTU without silent truncation.
 *
 * Uses full JSON (<= 240B) when it fits eff_mtu; otherwise falls back to a valid compact JSON summary
 * (<= 20B, compatible with ATT MTU 23B) and sets *out_degraded = true.
 * Returns false if even the compact summary exceeds eff_mtu or out_cap.
 */
bool ble_prov_format_status_notify(const ble_status_snapshot_t *snap,
                                   uint16_t att_mtu,
                                   char *out_buf, size_t out_cap,
                                   size_t *out_len,
                                   bool *out_degraded);

/**
 * @brief Initialize the Device Status Notify coalescing & priority scheduler.
 */
void ble_notify_sched_init(ble_notify_sched_t *sched, uint32_t min_interval_ms);

/**
 * @brief Push a periodic telemetry snapshot (latest-value overwrite coalescing).
 */
bool ble_notify_sched_push_periodic(ble_notify_sched_t *sched, const void *data, size_t len);

/**
 * @brief Push a high-priority critical state-change notification (bypasses rate-limit).
 *        Returns false and increments critical_dropped if the critical queue is full.
 */
bool ble_notify_sched_push_critical(ble_notify_sched_t *sched, const void *data, size_t len);

/**
 * @brief Pop the next due notification (critical events always precede rate-limited periodic telemetry).
 */
bool ble_notify_sched_pop(ble_notify_sched_t *sched, uint64_t now_ms,
                          void *out_buf, size_t out_cap,
                          size_t *out_len, bool *out_is_critical);

#ifdef __cplusplus
}
#endif
