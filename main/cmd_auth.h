#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "cJSON.h"
#include "esp_err.h"
#include "sdkconfig.h"

#ifdef CONFIG_GATEWAY_CMD_AUTH_REQUIRED
#define CMD_AUTH_REQUIRED_FLAG 1
#else
#define CMD_AUTH_REQUIRED_FLAG 0
#endif

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize command authentication module and load HMAC key from
 *        read-only NVS namespace "gw_sec" ("cmd_hmac_key").
 *
 * Absence of a provisioned key is non-fatal (returns ESP_ERR_NOT_FOUND);
 * enforcement depends on CONFIG_GATEWAY_CMD_AUTH_REQUIRED.
 */
esp_err_t cmd_auth_init(void);

/**
 * @brief Return true if a valid HMAC-SHA256 key (16..64 bytes) is loaded from NVS.
 */
bool cmd_auth_has_key(void);

/**
 * @brief Verify a parsed downlink JSON command against HMAC-SHA256, time window,
 *        and recent-nonce anti-replay cache.
 *
 * @param root        Parsed cJSON object of the incoming command.
 * @param time_synced True if SNTP epoch time is synchronized (false = monotonic uptime fallback).
 * @param now_sec     Current gateway clock in seconds (epoch if time_synced, else uptime_s).
 * @param err_out     Output static error string on failure (e.g. "auth_invalid_sig").
 * @return true if authorized (or allowed by dev-mode bypass), false otherwise.
 */
bool cmd_auth_verify(const cJSON *root, bool time_synced, int64_t now_sec, const char **err_out);

#ifdef __cplusplus
}
#endif
