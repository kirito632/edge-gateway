#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    EDGE_OTA_STATE_IDLE = 0,
    EDGE_OTA_STATE_RUNNING,
    EDGE_OTA_STATE_REBOOTING,
} edge_ota_state_t;

typedef struct {
    char partition_label[17];
    char fw_version[32];
    char ota_state_str[20];
    bool pending_verify;
    bool rollback_available;
} edge_ota_info_t;

typedef void (*edge_ota_done_cb_t)(esp_err_t result, const char *new_version,
                                   const char *err_msg, void *user_ctx);

/**
 * @brief Query currently running partition label, firmware version, and OTA rollback state.
 */
void edge_ota_get_info(edge_ota_info_t *info);

/**
 * @brief Return true if the running OTA image is awaiting self-test confirmation.
 */
bool edge_ota_is_pending_verify(void);

/**
 * @brief Return the current asynchronous OTA execution state.
 */
edge_ota_state_t edge_ota_get_state(void);

/**
 * @brief Confirm the running OTA image as valid and cancel bootloader rollback (idempotent).
 */
esp_err_t edge_ota_confirm_valid(void);

/**
 * @brief Mark the running image invalid and roll back to the previous valid OTA partition.
 *
 * @return ESP_ERR_OTA_ROLLBACK_INVALID_STATE if no valid rollback target exists;
 *         otherwise does not return (reboots device).
 */
esp_err_t edge_ota_rollback_and_reboot(const char *reason);

/**
 * @brief Start an asynchronous HTTP/HTTPS OTA firmware upgrade in a dedicated FreeRTOS task.
 *
 * @param url               http:// or https:// URL of the target .bin image.
 * @param force             If false, skip upgrade when remote image version matches running version.
 * @param http_timeout_ms   Network timeout in milliseconds (0 uses default 10000ms).
 * @param done_cb           Optional completion callback invoked before reboot (on success) or on failure.
 * @param user_ctx          Opaque pointer passed to done_cb.
 * @param target_label      Optional output buffer receiving the target OTA partition label (e.g. "ota_1").
 * @param target_label_len  Size of target_label buffer.
 * @return ESP_OK if OTA task started, ESP_ERR_INVALID_ARG on bad URL,
 *         ESP_ERR_NOT_ALLOWED if running image is still PENDING_VERIFY,
 *         ESP_ERR_INVALID_STATE if an OTA is already running, or ESP_FAIL on task creation error.
 */
esp_err_t edge_ota_start_async(const char *url, bool force, uint32_t http_timeout_ms,
                               edge_ota_done_cb_t done_cb, void *user_ctx,
                               char *target_label, size_t target_label_len);

#ifdef __cplusplus
}
#endif
