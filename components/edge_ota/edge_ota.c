#include "edge_ota.h"
#include "edge_storage.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_https_ota.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"

static const char *TAG = "edge_ota";

#define OTA_URL_MAX_LEN         320
#define OTA_TASK_STACK_SIZE     8192
#define OTA_TASK_PRIORITY       4
#define OTA_TASK_CORE_ID        0
#define OTA_DEFAULT_TIMEOUT_MS  10000U

typedef struct {
    char               url[OTA_URL_MAX_LEN];
    bool               force;
    uint32_t           http_timeout_ms;
    edge_ota_done_cb_t done_cb;
    void              *user_ctx;
} ota_task_params_t;

static portMUX_TYPE     s_ota_lock  = portMUX_INITIALIZER_UNLOCKED;
static edge_ota_state_t s_ota_state = EDGE_OTA_STATE_IDLE;

static const char *ota_img_state_to_str(esp_ota_img_states_t st)
{
    switch (st) {
    case ESP_OTA_IMG_NEW:            return "new";
    case ESP_OTA_IMG_PENDING_VERIFY: return "pending_verify";
    case ESP_OTA_IMG_VALID:          return "valid";
    case ESP_OTA_IMG_INVALID:        return "invalid";
    case ESP_OTA_IMG_ABORTED:        return "aborted";
    case ESP_OTA_IMG_UNDEFINED:      return "undefined";
    default:                         return "unknown";
    }
}

static bool parse_semver_triplet(const char *ver, int out[3])
{
    if (!ver) {
        return false;
    }
    if (*ver == 'v' || *ver == 'V') {
        ver++;
    }
    if (*ver < '0' || *ver > '9') {
        return false;
    }
    out[0] = 0;
    out[1] = 0;
    out[2] = 0;
    char *end = NULL;
    long v0 = strtol(ver, &end, 10);
    if (end == ver || v0 < 0) {
        return false;
    }
    out[0] = (int)v0;
    if (*end == '.') {
        const char *p1 = end + 1;
        long v1 = strtol(p1, &end, 10);
        if (end == p1 || v1 < 0) {
            return false;
        }
        out[1] = (int)v1;
        if (*end == '.') {
            const char *p2 = end + 1;
            long v2 = strtol(p2, &end, 10);
            if (end == p2 || v2 < 0) {
                return false;
            }
            out[2] = (int)v2;
        }
    }
    return true;
}

static int compare_fw_versions(const char *new_ver, const char *cur_ver)
{
    int nv[3], cv[3];
    if (parse_semver_triplet(new_ver, nv) && parse_semver_triplet(cur_ver, cv)) {
        for (int i = 0; i < 3; i++) {
            if (nv[i] != cv[i]) {
                return (nv[i] > cv[i]) ? 1 : -1;
            }
        }
        return 0;
    }
    return strcmp(new_ver ? new_ver : "", cur_ver ? cur_ver : "");
}

static bool is_valid_ota_url(const char *url)
{
    if (!url) {
        return false;
    }
    size_t len = strlen(url);
    if (len < 10 || len >= OTA_URL_MAX_LEN) {
        return false;
    }
    return (strncmp(url, "http://", 7) == 0) || (strncmp(url, "https://", 8) == 0);
}

void edge_ota_get_info(edge_ota_info_t *info)
{
    if (!info) {
        return;
    }
    memset(info, 0, sizeof(*info));

    const esp_app_desc_t *app_desc = esp_app_get_description();
    if (app_desc) {
        snprintf(info->fw_version, sizeof(info->fw_version), "%s", app_desc->version);
    } else {
        snprintf(info->fw_version, sizeof(info->fw_version), "unknown");
    }

    const esp_partition_t *running = esp_ota_get_running_partition();
    if (running) {
        snprintf(info->partition_label, sizeof(info->partition_label), "%s", running->label);
        esp_ota_img_states_t img_state = ESP_OTA_IMG_UNDEFINED;
        if (esp_ota_get_state_partition(running, &img_state) == ESP_OK) {
            snprintf(info->ota_state_str, sizeof(info->ota_state_str), "%s",
                     ota_img_state_to_str(img_state));
            info->pending_verify = (img_state == ESP_OTA_IMG_PENDING_VERIFY);
        } else {
            snprintf(info->ota_state_str, sizeof(info->ota_state_str), "not_ota");
        }
    } else {
        snprintf(info->partition_label, sizeof(info->partition_label), "unknown");
        snprintf(info->ota_state_str, sizeof(info->ota_state_str), "unknown");
    }

    info->rollback_available = esp_ota_check_rollback_is_possible();
}

bool edge_ota_is_pending_verify(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (!running) {
        return false;
    }
    esp_ota_img_states_t img_state = ESP_OTA_IMG_UNDEFINED;
    if (esp_ota_get_state_partition(running, &img_state) != ESP_OK) {
        return false;
    }
    return (img_state == ESP_OTA_IMG_PENDING_VERIFY);
}

edge_ota_state_t edge_ota_get_state(void)
{
    portENTER_CRITICAL(&s_ota_lock);
    edge_ota_state_t st = s_ota_state;
    portEXIT_CRITICAL(&s_ota_lock);
    return st;
}

esp_err_t edge_ota_confirm_valid(void)
{
    if (!edge_ota_is_pending_verify()) {
        return ESP_OK;
    }
    esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
    if (err == ESP_OK) {
        const esp_partition_t *running = esp_ota_get_running_partition();
        ESP_LOGI(TAG, "Self-test passed: marked '%s' VALID (rollback cancelled)",
                 running ? running->label : "?");
        edge_syslog_writef(GW_LOG_INFO, "OTA valid: %s", running ? running->label : "?");
    } else {
        ESP_LOGE(TAG, "Failed to mark app valid: %s", esp_err_to_name(err));
        edge_syslog_writef(GW_LOG_ERROR, "OTA confirm err: %s", esp_err_to_name(err));
    }
    return err;
}

esp_err_t edge_ota_rollback_and_reboot(const char *reason)
{
    const char *why = reason ? reason : "unspecified";
    if (!esp_ota_check_rollback_is_possible()) {
        ESP_LOGW(TAG, "Rollback requested (%s) but no valid previous OTA partition exists", why);
        edge_syslog_writef(GW_LOG_WARN, "Rollback N/A: %s", why);
        return ESP_ERR_OTA_ROLLBACK_INVALID_STATE;
    }

    ESP_LOGE(TAG, "Triggering OTA rollback & reboot (reason: %s)...", why);
    edge_syslog_writef(GW_LOG_ERROR, "OTA rollback: %s", why);
    (void)edge_syslog_flush(1000);
    vTaskDelay(pdMS_TO_TICKS(300));

    esp_err_t err = esp_ota_mark_app_invalid_rollback_and_reboot();
    /* Only reached if rollback API fails unexpectedly */
    ESP_LOGE(TAG, "esp_ota_mark_app_invalid_rollback_and_reboot failed: %s", esp_err_to_name(err));
    return err;
}

static void ota_worker_task(void *arg)
{
    ota_task_params_t *params = (ota_task_params_t *)arg;
    esp_https_ota_handle_t ota_handle = NULL;
    esp_err_t err = ESP_FAIL;
    char new_ver[32] = "";
    const char *err_msg = NULL;

    bool is_https = (strncmp(params->url, "https://", 8) == 0);
    ESP_LOGI(TAG, "[Core %d] Starting %s OTA (force=%d)",
             xPortGetCoreID(), is_https ? "HTTPS" : "HTTP", params->force ? 1 : 0);
    edge_syslog_writef(GW_LOG_INFO, "OTA start (%s)", is_https ? "HTTPS" : "HTTP");

    esp_http_client_config_t http_cfg = {
        .url               = params->url,
        .timeout_ms        = (int)(params->http_timeout_ms > 0 ? params->http_timeout_ms : OTA_DEFAULT_TIMEOUT_MS),
        .keep_alive_enable = true,
        .buffer_size       = 2048,
        .buffer_size_tx    = 1024,
        .crt_bundle_attach = is_https ? esp_crt_bundle_attach : NULL,
    };

    esp_https_ota_config_t ota_cfg = {
        .http_config = &http_cfg,
    };

    err = esp_https_ota_begin(&ota_cfg, &ota_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_https_ota_begin failed: %s", esp_err_to_name(err));
        err_msg = "ota_begin_failed";
        goto finish;
    }

    esp_app_desc_t new_app_desc;
    err = esp_https_ota_get_img_desc(ota_handle, &new_app_desc);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_https_ota_get_img_desc failed: %s", esp_err_to_name(err));
        err_msg = "invalid_image_header";
        goto abort_ota;
    }
    snprintf(new_ver, sizeof(new_ver), "%s", new_app_desc.version);

    const esp_app_desc_t *cur_app_desc = esp_app_get_description();
    if (cur_app_desc) {
        int ver_cmp = compare_fw_versions(new_app_desc.version, cur_app_desc->version);
        if (!params->force && ver_cmp == 0) {
            ESP_LOGW(TAG, "Remote version '%s' matches running version; skipping (set force=true to override)",
                     new_app_desc.version);
            err = ESP_ERR_INVALID_VERSION;
            err_msg = "same_version";
            goto abort_ota;
        }
        if (!params->force && ver_cmp < 0) {
            ESP_LOGW(TAG, "Remote version '%s' is older than running '%s'; downgrade rejected (set force=true to override)",
                     new_app_desc.version, cur_app_desc->version);
            err = ESP_ERR_INVALID_VERSION;
            err_msg = "downgrade_rejected";
            goto abort_ota;
        }
        if (params->force && ver_cmp < 0) {
            ESP_LOGW(TAG, "Force downgrade authorized: v%s -> v%s",
                     cur_app_desc->version, new_app_desc.version);
        }
    }

    ESP_LOGI(TAG, "Downloading firmware v%s (current v%s)...",
             new_app_desc.version, cur_app_desc ? cur_app_desc->version : "?");

    int last_pct = -10;
    while (1) {
        err = esp_https_ota_perform(ota_handle);
        if (err != ESP_ERR_HTTPS_OTA_IN_PROGRESS) {
            break;
        }
        int total = esp_https_ota_get_image_size(ota_handle);
        int read  = esp_https_ota_get_image_len_read(ota_handle);
        if (total > 0) {
            int pct = (read * 100) / total;
            if (pct >= last_pct + 10) {
                last_pct = pct;
                ESP_LOGI(TAG, "OTA progress: %d%% (%d / %d bytes)", pct, read, total);
            }
        }
    }

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_https_ota_perform failed: %s", esp_err_to_name(err));
        err_msg = "ota_download_failed";
        goto abort_ota;
    }

    if (!esp_https_ota_is_complete_data_received(ota_handle)) {
        ESP_LOGE(TAG, "OTA image incomplete");
        err = ESP_ERR_INVALID_SIZE;
        err_msg = "ota_incomplete";
        goto abort_ota;
    }

    err = esp_https_ota_finish(ota_handle);
    ota_handle = NULL;
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_https_ota_finish failed: %s", esp_err_to_name(err));
        err_msg = (err == ESP_ERR_OTA_VALIDATE_FAILED) ? "image_validate_failed" : "ota_finish_failed";
        goto finish;
    }

    portENTER_CRITICAL(&s_ota_lock);
    s_ota_state = EDGE_OTA_STATE_REBOOTING;
    portEXIT_CRITICAL(&s_ota_lock);

    ESP_LOGI(TAG, "OTA succeeded (v%s). Rebooting into new partition for self-test...", new_ver);
    edge_syslog_writef(GW_LOG_INFO, "OTA OK v%s, reboot", new_ver);
    (void)edge_syslog_flush(1000);

    if (params->done_cb) {
        params->done_cb(ESP_OK, new_ver, NULL, params->user_ctx);
    }
    free(params);
    vTaskDelay(pdMS_TO_TICKS(800));
    esp_restart();
    vTaskDelete(NULL);
    return;

abort_ota:
    if (ota_handle) {
        esp_https_ota_abort(ota_handle);
        ota_handle = NULL;
    }

finish:
    portENTER_CRITICAL(&s_ota_lock);
    s_ota_state = EDGE_OTA_STATE_IDLE;
    portEXIT_CRITICAL(&s_ota_lock);

    edge_syslog_writef(GW_LOG_ERROR, "OTA fail: %s", err_msg ? err_msg : esp_err_to_name(err));
    if (params->done_cb) {
        params->done_cb(err, new_ver, err_msg ? err_msg : esp_err_to_name(err), params->user_ctx);
    }
    free(params);
    vTaskDelete(NULL);
}

esp_err_t edge_ota_start_async(const char *url, bool force, uint32_t http_timeout_ms,
                               edge_ota_done_cb_t done_cb, void *user_ctx,
                               char *target_label, size_t target_label_len)
{
    if (!is_valid_ota_url(url)) {
        return ESP_ERR_INVALID_ARG;
    }

    if (edge_ota_is_pending_verify()) {
        ESP_LOGW(TAG, "OTA rejected: running partition is still PENDING_VERIFY");
        return ESP_ERR_NOT_ALLOWED;
    }

    const esp_partition_t *update_part = esp_ota_get_next_update_partition(NULL);
    if (!update_part) {
        ESP_LOGE(TAG, "No target OTA partition available");
        return ESP_ERR_NOT_FOUND;
    }

    portENTER_CRITICAL(&s_ota_lock);
    if (s_ota_state != EDGE_OTA_STATE_IDLE) {
        portEXIT_CRITICAL(&s_ota_lock);
        return ESP_ERR_INVALID_STATE;
    }
    s_ota_state = EDGE_OTA_STATE_RUNNING;
    portEXIT_CRITICAL(&s_ota_lock);

    ota_task_params_t *params = calloc(1, sizeof(ota_task_params_t));
    if (!params) {
        portENTER_CRITICAL(&s_ota_lock);
        s_ota_state = EDGE_OTA_STATE_IDLE;
        portEXIT_CRITICAL(&s_ota_lock);
        return ESP_ERR_NO_MEM;
    }

    snprintf(params->url, sizeof(params->url), "%s", url);
    params->force           = force;
    params->http_timeout_ms = http_timeout_ms;
    params->done_cb         = done_cb;
    params->user_ctx        = user_ctx;

    if (target_label && target_label_len > 0) {
        snprintf(target_label, target_label_len, "%s", update_part->label);
    }

    BaseType_t ok = xTaskCreatePinnedToCore(
        ota_worker_task, "edge_ota_task", OTA_TASK_STACK_SIZE,
        params, OTA_TASK_PRIORITY, NULL, OTA_TASK_CORE_ID);
    if (ok != pdPASS) {
        free(params);
        portENTER_CRITICAL(&s_ota_lock);
        s_ota_state = EDGE_OTA_STATE_IDLE;
        portEXIT_CRITICAL(&s_ota_lock);
        return ESP_FAIL;
    }

    return ESP_OK;
}
