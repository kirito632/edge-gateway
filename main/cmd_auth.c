#include "cmd_auth.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "edge_storage.h"
#include "esp_log.h"
#include "mbedtls/md.h"
#include "nvs.h"
#include "sdkconfig.h"

static const char *TAG = "cmd_auth";

#define CMD_AUTH_NVS_NS       "gw_sec"
#define CMD_AUTH_NVS_KEY      "cmd_hmac_key"
#define CMD_AUTH_KEY_MIN_LEN  16U
#define CMD_AUTH_KEY_MAX_LEN  64U
#define CMD_AUTH_NONCE_MAX    32U
#define CMD_AUTH_REPLAY_SLOTS 16U
#define CMD_AUTH_MAX_FIELDS   16U
#define CMD_AUTH_CANON_MAX    512U

static uint8_t s_hmac_key[CMD_AUTH_KEY_MAX_LEN];
static size_t  s_hmac_key_len = 0;

static char    s_replay_nonces[CMD_AUTH_REPLAY_SLOTS][CMD_AUTH_NONCE_MAX + 1];
static size_t  s_replay_head  = 0;
static size_t  s_replay_count = 0;

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool hex_to_bytes_32(const char *hex, uint8_t out[32])
{
    if (!hex || strlen(hex) != 64U) {
        return false;
    }
    for (size_t i = 0; i < 32U; i++) {
        int hi = hex_nibble(hex[i * 2U]);
        int lo = hex_nibble(hex[i * 2U + 1U]);
        if (hi < 0 || lo < 0) {
            return false;
        }
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return true;
}

static bool replay_cache_contains(const char *nonce)
{
    for (size_t i = 0; i < s_replay_count; i++) {
        if (strcmp(s_replay_nonces[i], nonce) == 0) {
            return true;
        }
    }
    return false;
}

static void replay_cache_record(const char *nonce)
{
    strncpy(s_replay_nonces[s_replay_head], nonce, CMD_AUTH_NONCE_MAX);
    s_replay_nonces[s_replay_head][CMD_AUTH_NONCE_MAX] = '\0';
    s_replay_head = (s_replay_head + 1U) % CMD_AUTH_REPLAY_SLOTS;
    if (s_replay_count < CMD_AUTH_REPLAY_SLOTS) {
        s_replay_count++;
    }
}

static int cmp_cjson_key(const void *a, const void *b)
{
    const cJSON *ja = *(const cJSON *const *)a;
    const cJSON *jb = *(const cJSON *const *)b;
    return strcmp(ja->string, jb->string);
}

static bool build_canonical_json(const cJSON *root, char *buf, size_t buf_size, size_t *out_len)
{
    const cJSON *items[CMD_AUTH_MAX_FIELDS];
    size_t count = 0;

    for (const cJSON *child = root->child; child != NULL; child = child->next) {
        if (!child->string || strcmp(child->string, "sig") == 0) {
            continue;
        }
        if (count >= CMD_AUTH_MAX_FIELDS) {
            return false;
        }
        items[count++] = child;
    }

    if (count > 1U) {
        qsort(items, count, sizeof(items[0]), cmp_cjson_key);
    }

    size_t pos = 0;
    if (buf_size < 3U) {
        return false;
    }
    buf[pos++] = '{';

    for (size_t i = 0; i < count; i++) {
        char *val_str = cJSON_PrintUnformatted((cJSON *)items[i]);
        if (!val_str) {
            return false;
        }
        int n = snprintf(buf + pos, buf_size - pos, "%s\"%s\":%s",
                         (i > 0U) ? "," : "", items[i]->string, val_str);
        cJSON_free(val_str);
        if (n <= 0 || pos + (size_t)n + 2U >= buf_size) {
            return false;
        }
        pos += (size_t)n;
    }

    buf[pos++] = '}';
    buf[pos]   = '\0';
    *out_len   = pos;
    return true;
}

esp_err_t cmd_auth_init(void)
{
    memset(s_hmac_key, 0, sizeof(s_hmac_key));
    s_hmac_key_len = 0;
    memset(s_replay_nonces, 0, sizeof(s_replay_nonces));
    s_replay_head  = 0;
    s_replay_count = 0;

    nvs_handle_t handle;
    esp_err_t err = nvs_open(CMD_AUTH_NVS_NS, NVS_READONLY, &handle);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Auth key NVS namespace '%s' not provisioned (%s); required=%d",
                 CMD_AUTH_NVS_NS, esp_err_to_name(err),
                 CMD_AUTH_REQUIRED_FLAG);
        return err;
    }

    size_t len = sizeof(s_hmac_key);
    err = nvs_get_blob(handle, CMD_AUTH_NVS_KEY, s_hmac_key, &len);
    if (err != ESP_OK) {
        char str_buf[CMD_AUTH_KEY_MAX_LEN + 1];
        size_t str_len = sizeof(str_buf);
        esp_err_t serr = nvs_get_str(handle, CMD_AUTH_NVS_KEY, str_buf, &str_len);
        if (serr == ESP_OK && str_len > 1U) {
            len = str_len - 1U; /* exclude NUL terminator */
            memcpy(s_hmac_key, str_buf, len);
            memset(str_buf, 0, sizeof(str_buf));
            err = ESP_OK;
        }
    }
    nvs_close(handle);

    if (err != ESP_OK || len < CMD_AUTH_KEY_MIN_LEN || len > CMD_AUTH_KEY_MAX_LEN) {
        memset(s_hmac_key, 0, sizeof(s_hmac_key));
        s_hmac_key_len = 0;
        ESP_LOGW(TAG, "Auth key '%s' invalid or missing (err=%s, len=%u)",
                 CMD_AUTH_NVS_KEY, esp_err_to_name(err), (unsigned)len);
        return (err == ESP_OK) ? ESP_ERR_INVALID_SIZE : err;
    }

    s_hmac_key_len = len;
    ESP_LOGI(TAG, "Loaded downlink HMAC-SHA256 key from NVS '%s' (%u bytes, required=%d)",
             CMD_AUTH_NVS_NS, (unsigned)s_hmac_key_len,
             CMD_AUTH_REQUIRED_FLAG);
    return ESP_OK;
}

bool cmd_auth_has_key(void)
{
    return s_hmac_key_len >= CMD_AUTH_KEY_MIN_LEN;
}

static bool json_has_duplicate_keys(const cJSON *node)
{
    if (!node) {
        return false;
    }
    if (cJSON_IsObject(node)) {
        for (const cJSON *a = node->child; a != NULL; a = a->next) {
            for (const cJSON *b = a->next; b != NULL; b = b->next) {
                if (a->string && b->string && strcmp(a->string, b->string) == 0) {
                    return true;
                }
            }
            if (json_has_duplicate_keys(a)) {
                return true;
            }
        }
    } else if (cJSON_IsArray(node)) {
        for (const cJSON *a = node->child; a != NULL; a = a->next) {
            if (json_has_duplicate_keys(a)) {
                return true;
            }
        }
    }
    return false;
}

bool cmd_auth_verify(const cJSON *root, bool time_synced, int64_t now_sec, const char **err_out)
{
    static const char *s_default_err = "auth_invalid_sig";
    if (err_out) {
        *err_out = NULL;
    }
    if (!root || !cJSON_IsObject(root)) {
        if (err_out) *err_out = "invalid_json";
        return false;
    }

    /* Reject duplicate keys anywhere in the JSON tree before DEV_BYPASS or sig extraction */
    if (json_has_duplicate_keys(root)) {
        ESP_LOGW(TAG, "CMD auth rejected: duplicate JSON key");
        if (err_out) *err_out = "invalid_json";
        return false;
    }

    const cJSON *sig_item = cJSON_GetObjectItemCaseSensitive(root, "sig");
#if !CONFIG_GATEWAY_CMD_AUTH_REQUIRED
    if (!sig_item) {
        /* Dev/Wokwi mode: unsigned commands allowed when CONFIG_GATEWAY_CMD_AUTH_REQUIRED=n */
        return true;
    }
#endif

    if (!cmd_auth_has_key()) {
        if (err_out) *err_out = "auth_key_missing";
        return false;
    }

    const cJSON *ts_item    = cJSON_GetObjectItemCaseSensitive(root, "ts");
    const cJSON *nonce_item = cJSON_GetObjectItemCaseSensitive(root, "nonce");
    if (!cJSON_IsString(sig_item) || !sig_item->valuestring ||
        !cJSON_IsNumber(ts_item) ||
        !cJSON_IsString(nonce_item) || !nonce_item->valuestring) {
        if (err_out) *err_out = "auth_missing";
        return false;
    }

    size_t nonce_len = strlen(nonce_item->valuestring);
    if (nonce_len == 0U || nonce_len > CMD_AUTH_NONCE_MAX) {
        if (err_out) *err_out = "auth_missing";
        return false;
    }

    /* Prevent cross-reboot replay when SNTP is unsynced by binding signed commands to boot_id */
    uint32_t cur_boot_id = edge_storage_get_boot_id();
    const cJSON *boot_item = cJSON_GetObjectItemCaseSensitive(root, "boot");
    if (!time_synced) {
        if (!cJSON_IsNumber(boot_item) ||
            !isfinite(boot_item->valuedouble) ||
            boot_item->valuedouble < 1.0 ||
            boot_item->valuedouble > (double)UINT32_MAX ||
            (double)(uint32_t)boot_item->valuedouble != boot_item->valuedouble ||
            (uint32_t)boot_item->valuedouble != cur_boot_id) {
            ESP_LOGW(TAG, "CMD auth rejected: boot_id mismatch while SNTP unsynced");
            if (err_out) *err_out = "auth_boot_mismatch";
            return false;
        }
    } else if (boot_item != NULL) {
        if (!cJSON_IsNumber(boot_item) ||
            !isfinite(boot_item->valuedouble) ||
            boot_item->valuedouble < 1.0 ||
            boot_item->valuedouble > (double)UINT32_MAX ||
            (double)(uint32_t)boot_item->valuedouble != boot_item->valuedouble ||
            (uint32_t)boot_item->valuedouble != cur_boot_id) {
            ESP_LOGW(TAG, "CMD auth rejected: optional boot_id mismatch");
            if (err_out) *err_out = "auth_boot_mismatch";
            return false;
        }
    }

    uint8_t provided_mac[32];
    if (!hex_to_bytes_32(sig_item->valuestring, provided_mac)) {
        if (err_out) *err_out = s_default_err;
        return false;
    }

    /* Validate finite range before float->int64 conversion to prevent C11 UB / signed overflow */
    if (!isfinite(ts_item->valuedouble) ||
        ts_item->valuedouble < 0.0 ||
        ts_item->valuedouble > 1e12) {
        ESP_LOGW(TAG, "CMD auth rejected: timestamp out of representable range");
        if (err_out) *err_out = "auth_expired";
        return false;
    }
    int64_t cmd_ts = (int64_t)ts_item->valuedouble;
    int64_t skew   = now_sec - cmd_ts;
    if (skew < 0) {
        skew = -skew;
    }
    if (skew > (int64_t)CONFIG_GATEWAY_CMD_AUTH_WINDOW_S) {
        ESP_LOGW(TAG, "CMD auth rejected: timestamp outside %ds window (synced=%d)",
                 CONFIG_GATEWAY_CMD_AUTH_WINDOW_S, time_synced ? 1 : 0);
        if (err_out) *err_out = "auth_expired";
        return false;
    }

    if (replay_cache_contains(nonce_item->valuestring)) {
        ESP_LOGW(TAG, "CMD auth rejected: replayed nonce");
        if (err_out) *err_out = "auth_replay";
        return false;
    }

    char canon[CMD_AUTH_CANON_MAX];
    size_t canon_len = 0;
    if (!build_canonical_json(root, canon, sizeof(canon), &canon_len)) {
        if (err_out) *err_out = s_default_err;
        return false;
    }

    const mbedtls_md_info_t *md_info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (!md_info) {
        if (err_out) *err_out = s_default_err;
        return false;
    }

    uint8_t expected_mac[32];
    int mret = mbedtls_md_hmac(md_info,
                               s_hmac_key, s_hmac_key_len,
                               (const unsigned char *)canon, canon_len,
                               expected_mac);
    if (mret != 0) {
        if (err_out) *err_out = s_default_err;
        return false;
    }

    /* Constant-time MAC comparison */
    uint8_t diff = 0;
    for (size_t i = 0; i < sizeof(expected_mac); i++) {
        diff |= (uint8_t)(expected_mac[i] ^ provided_mac[i]);
    }
    memset(expected_mac, 0, sizeof(expected_mac));

    if (diff != 0) {
        ESP_LOGW(TAG, "CMD auth rejected: HMAC-SHA256 mismatch");
        if (err_out) *err_out = s_default_err;
        return false;
    }

    replay_cache_record(nonce_item->valuestring);
    return true;
}
