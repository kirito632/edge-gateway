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

/**
 * @brief Initialize NVS, Flash partitions (cache + syslog) and FreeRTOS mutexes.
 */
esp_err_t edge_storage_init(void);

/**
 * @brief Return the monotonic persistent boot ID incremented once per boot in NVS ("gw_sys").
 */
uint32_t edge_storage_get_boot_id(void);

/**
 * @brief Load persistent gateway config from NVS (falls back to safe defaults on first boot).
 */
esp_err_t edge_config_load(gateway_config_t *out_cfg);

/**
 * @brief Persist gateway config to NVS (commits only when values change to minimize Flash wear).
 */
esp_err_t edge_config_save(const gateway_config_t *cfg);

/**
 * @brief Erase persisted config in NVS and optionally return factory defaults.
 */
esp_err_t edge_config_reset(gateway_config_t *out_defaults);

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
