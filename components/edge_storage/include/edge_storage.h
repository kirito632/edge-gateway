#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GW_CFG_POLL_INTERVAL_DEFAULT_MS 1000U
#define GW_CFG_POLL_INTERVAL_MIN_MS     500U
#define GW_CFG_POLL_INTERVAL_MAX_MS     60000U

typedef struct {
    uint32_t poll_interval_ms;
    bool     relay_state;
} gateway_config_t;

#define GW_NET_CFG_MAGIC      0x47574E43U /* "GWNC" */
#define GW_NET_CFG_VERSION_V1 1U
#define GW_NET_CFG_VERSION    2U

typedef struct {
    char uri[128];
    char client_id[64];
    char username[65]; /* 0..64B printable UTF-8/ASCII + '\0' */
    char password[65]; /* 0..64B printable UTF-8/ASCII + '\0' */
} gateway_mqtt_cfg_t;

typedef struct {
    uint32_t           magic;         /* offset 0,   4B: 0x47574E43 "GWNC" */
    uint16_t           version;       /* offset 4,   2B: current = 2 */
    uint16_t           reserved;      /* offset 6,   2B */
    char               wifi_ssid[33]; /* offset 8,  33B: 1..32B + '\0' */
    char               wifi_pass[65]; /* offset 41, 65B: 0 / 8..63 printable ASCII / 64 hex + '\0' */
    gateway_mqtt_cfg_t mqtt;          /* offset 106, 322B (128+64+65+65) */
    uint8_t            has_wifi;      /* offset 428, 1B */
    uint8_t            has_mqtt;      /* offset 429, 1B */
    uint8_t            pad[2];        /* offset 430, 2B explicit padding before crc32 */
    uint32_t           crc32;         /* offset 432, 4B: covers bytes 0..431 */
} gateway_net_config_t;

_Static_assert(offsetof(gateway_net_config_t, crc32) == 432, "net_cfg v2 layout");
_Static_assert(sizeof(gateway_net_config_t) == 436, "net_cfg v2 size");

typedef enum {
    GW_LOG_INFO = 0,
    GW_LOG_WARN,
    GW_LOG_ERROR,
} gw_log_level_t;

typedef struct {
    gw_log_level_t level;
    uint32_t       timestamp_ms;
    char           msg[56];
} edge_syslog_record_t;

typedef struct {
    uint32_t boot_id;
    uint32_t seq;
    uint32_t timestamp_ms;
    float    temperature;
    float    humidity;
    float    light_lux;
    bool     relay_state;
    uint8_t  quality_mask;
} edge_telemetry_record_t;

/**
 * @brief Initialize NVS, Flash partitions (cache + syslog) and FreeRTOS mutexes.
 */
esp_err_t edge_storage_init(void);

/**
 * @brief Return the monotonic persistent boot ID incremented once per boot in NVS ("gw_sys").
 */
uint32_t edge_storage_get_boot_id(void);

/**
 * @brief Inject whether the running OTA image is currently in PENDING_VERIFY state.
 *        During PENDING_VERIFY, cache stays in v2-compatible mode and defers v3 upgrade.
 */
void edge_storage_set_ota_pending_verify(bool pending);

/**
 * @brief Load persistent gateway config from NVS (falls back to safe defaults on first boot).
 */
esp_err_t edge_config_load(gateway_config_t *out_cfg);

/**
 * @brief Persist gateway config to NVS (commits only when values change to minimize Flash wear).
 */
esp_err_t edge_config_save(const gateway_config_t *cfg);

/**
 * @brief Erase persisted config in NVS ("gw_cfg" only; preserves "gw_net", "gw_sys", "gw_sec")
 *        and optionally return factory defaults.
 */
esp_err_t edge_config_reset(gateway_config_t *out_defaults);

/**
 * @brief Load persisted network config blob from independent NVS namespace "gw_net".
 *
 * @return ESP_OK when a valid magic/version/CRC32 blob is loaded;
 *         ESP_ERR_NOT_FOUND (with out_cfg zeroed) when absent or corrupted.
 */
esp_err_t edge_net_config_load(gateway_net_config_t *out_cfg);

/**
 * @brief Atomically persist network config blob in NVS namespace "gw_net" key "net_cfg".
 *        Commits only when normalized blob bytes differ from the stored blob.
 */
esp_err_t edge_net_config_save(const gateway_net_config_t *cfg);

/**
 * @brief Erase persisted network config in NVS namespace "gw_net" without affecting "gw_cfg".
 */
esp_err_t edge_net_config_reset(void);

/**
 * @brief Push a JSON telemetry payload into the offline Flash ring buffer.
 */
esp_err_t edge_cache_push(const char *json, size_t len);

/**
 * @brief Check whether there are unacknowledged cached entries waiting for upload.
 */
bool edge_cache_has_data(void);

/**
 * @brief Return number of pending unacknowledged records in the Flash cache partition.
 */
uint32_t edge_cache_pending_count(void);

/**
 * @brief Return cumulative count of records pushed to Flash cache since boot.
 */
uint32_t edge_cache_total_pushed(void);

/**
 * @brief Return cumulative count of cached records backfilled & acknowledged since boot.
 */
uint32_t edge_cache_total_drained(void);

/**
 * @brief Return cumulative count of corrupted/invalid cache slots invalidated since boot.
 */
uint32_t edge_cache_corrupt_count(void);

/**
 * @brief Peek the oldest unacknowledged entry without erasing it.
 */
esp_err_t edge_cache_peek(char *out_json, size_t max_len, size_t *out_len);

/**
 * @brief Mark the oldest entry as sent via NOR Flash bit-clearing (logical delete).
 */
esp_err_t edge_cache_ack(void);

/**
 * @brief Push a structured telemetry record into the offline Flash ring buffer (v3 binary or v2 compat).
 */
esp_err_t edge_cache_push_record(const edge_telemetry_record_t *rec);

/**
 * @brief Peek up to max_count oldest unacknowledged v3 records in FIFO order.
 *        Returns ESP_ERR_NOT_SUPPORTED when the cache is in v2 compatibility mode.
 */
esp_err_t edge_cache_peek_batch(edge_telemetry_record_t *out_recs, size_t max_count, size_t *out_count);

/**
 * @brief Mark up to count oldest v3 entries as sent via NOR Flash bit-clearing.
 */
esp_err_t edge_cache_ack_n(size_t count);

/**
 * @brief Return true if the cache is currently operating in compact v3 binary mode.
 */
bool edge_cache_is_v3_active(void);

/**
 * @brief Return bytes read from Flash during the most recent cold-boot cache scan.
 */
uint32_t edge_cache_last_scan_bytes(void);

/**
 * @brief Return duration in microseconds of the most recent cold-boot cache scan.
 */
uint32_t edge_cache_last_scan_us(void);

/**
 * @brief Append a structured log entry into the async syslog queue (non-blocking).
 */
esp_err_t edge_syslog_write(gw_log_level_t level, const char *msg);

/**
 * @brief Append a printf-formatted log entry into the async syslog queue (non-blocking).
 */
esp_err_t edge_syslog_writef(gw_log_level_t level, const char *fmt, ...);

/**
 * @brief Wait for queued syslog entries to be flushed to NOR Flash.
 */
esp_err_t edge_syslog_flush(uint32_t timeout_ms);

/**
 * @brief Return cumulative count of syslog entries dropped due to full async queue since boot.
 */
uint32_t edge_syslog_drop_count(void);

/**
 * @brief Return remaining stack high-water mark (in bytes) of the async syslog writer task, or 0 if not running.
 */
uint32_t edge_syslog_get_task_stack_hwm_bytes(void);

/**
 * @brief Return total valid log entries currently stored in the syslog Flash partition.
 */
uint32_t edge_syslog_count(void);

/**
 * @brief Read syslog entries from Flash in reverse chronological order (newest first).
 *
 * @param skip_newest Number of newest entries to skip (scroll offset).
 * @param out_records Destination array of records.
 * @param max_count   Maximum number of records to read.
 * @return Number of records actually read.
 */
size_t edge_syslog_read_reverse(uint32_t skip_newest,
                                edge_syslog_record_t *out_records,
                                size_t max_count);

#ifdef __cplusplus
}
#endif
