#include "storage_internal.h"
#include "esp_log.h"
#include "esp_rom_crc.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include <string.h>

static const char *TAG = "edge_config";

#define NVS_NS_CFG      "gw_cfg"
#define NVS_KEY_POLL_MS "poll_ms"
#define NVS_KEY_RELAY   "relay"

#define NVS_NS_NET      "gw_net"
#define NVS_KEY_NET_CFG "net_cfg"

static SemaphoreHandle_t s_cfg_mutex = NULL;

static void fill_default_config(gateway_config_t *cfg)
{
    cfg->poll_interval_ms = GW_CFG_POLL_INTERVAL_DEFAULT_MS;
    cfg->relay_state      = false;
}

esp_err_t edge_config_init_lock(void)
{
    if (!s_cfg_mutex) {
        s_cfg_mutex = xSemaphoreCreateMutex();
        if (!s_cfg_mutex) {
            return ESP_ERR_NO_MEM;
        }
    }
    return ESP_OK;
}

esp_err_t edge_config_load(gateway_config_t *out_cfg)
{
    if (!out_cfg) {
        return ESP_ERR_INVALID_ARG;
    }
    fill_default_config(out_cfg);

    if (!s_cfg_mutex) {
        return ESP_ERR_INVALID_STATE;
    }

    xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
    nvs_handle_t h = 0;
    esp_err_t err = nvs_open(NVS_NS_CFG, NVS_READONLY, &h);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        xSemaphoreGive(s_cfg_mutex);
        ESP_LOGI(TAG, "NVS config not found, using defaults (poll=%lums, relay=0)",
                 (unsigned long)out_cfg->poll_interval_ms);
        return ESP_OK;
    }
    if (err != ESP_OK) {
        xSemaphoreGive(s_cfg_mutex);
        return err;
    }

    uint32_t poll_ms = 0;
    if (nvs_get_u32(h, NVS_KEY_POLL_MS, &poll_ms) == ESP_OK &&
        poll_ms >= GW_CFG_POLL_INTERVAL_MIN_MS &&
        poll_ms <= GW_CFG_POLL_INTERVAL_MAX_MS) {
        out_cfg->poll_interval_ms = poll_ms;
    }

    uint8_t relay = 0;
    if (nvs_get_u8(h, NVS_KEY_RELAY, &relay) == ESP_OK) {
        out_cfg->relay_state = (relay != 0);
    }

    nvs_close(h);
    xSemaphoreGive(s_cfg_mutex);

    ESP_LOGI(TAG, "Loaded NVS config: poll=%lums, relay=%d",
             (unsigned long)out_cfg->poll_interval_ms, out_cfg->relay_state ? 1 : 0);
    return ESP_OK;
}

esp_err_t edge_config_save(const gateway_config_t *cfg)
{
    if (!cfg ||
        cfg->poll_interval_ms < GW_CFG_POLL_INTERVAL_MIN_MS ||
        cfg->poll_interval_ms > GW_CFG_POLL_INTERVAL_MAX_MS) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_cfg_mutex) {
        return ESP_ERR_INVALID_STATE;
    }

    xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
    nvs_handle_t h = 0;
    esp_err_t err = nvs_open(NVS_NS_CFG, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        xSemaphoreGive(s_cfg_mutex);
        return err;
    }

    bool dirty = false;
    uint32_t cur_poll = 0;
    if (nvs_get_u32(h, NVS_KEY_POLL_MS, &cur_poll) != ESP_OK || cur_poll != cfg->poll_interval_ms) {
        err = nvs_set_u32(h, NVS_KEY_POLL_MS, cfg->poll_interval_ms);
        if (err != ESP_OK) {
            nvs_close(h);
            xSemaphoreGive(s_cfg_mutex);
            return err;
        }
        dirty = true;
    }

    uint8_t cur_relay = 0xFF;
    uint8_t new_relay = cfg->relay_state ? 1 : 0;
    if (nvs_get_u8(h, NVS_KEY_RELAY, &cur_relay) != ESP_OK || cur_relay != new_relay) {
        err = nvs_set_u8(h, NVS_KEY_RELAY, new_relay);
        if (err != ESP_OK) {
            nvs_close(h);
            xSemaphoreGive(s_cfg_mutex);
            return err;
        }
        dirty = true;
    }

    if (dirty) {
        err = nvs_commit(h);
    }

    nvs_close(h);
    xSemaphoreGive(s_cfg_mutex);
    return err;
}

esp_err_t edge_config_reset(gateway_config_t *out_defaults)
{
    if (out_defaults) {
        fill_default_config(out_defaults);
    }
    if (!s_cfg_mutex) {
        return ESP_ERR_INVALID_STATE;
    }

    xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
    nvs_handle_t h = 0;
    esp_err_t err = nvs_open(NVS_NS_CFG, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_erase_all(h);
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    xSemaphoreGive(s_cfg_mutex);
    return err;
}

/* Legacy v1 network config blob (308B) for lossless upgrade load */
typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t reserved;
    char     wifi_ssid[33];
    char     wifi_pass[65];
    struct {
        char uri[128];
        char client_id[64];
    } mqtt;
    uint8_t  has_wifi;
    uint8_t  has_mqtt;
    uint8_t  pad[4];
    uint32_t crc32;
} gateway_net_config_v1_t;

_Static_assert(offsetof(gateway_net_config_v1_t, crc32) == 304, "net_cfg v1 layout");
_Static_assert(sizeof(gateway_net_config_v1_t) == 308, "net_cfg v1 size");

static uint32_t net_config_calc_crc(const gateway_net_config_t *cfg)
{
    return esp_rom_crc32_le(0, (const uint8_t *)cfg, offsetof(gateway_net_config_t, crc32));
}

static uint32_t net_config_v1_calc_crc(const gateway_net_config_v1_t *cfg)
{
    return esp_rom_crc32_le(0, (const uint8_t *)cfg, offsetof(gateway_net_config_v1_t, crc32));
}

static void copy_cstr_zero_padded(char *dst, size_t dst_size, const char *src)
{
    if (!dst || dst_size == 0 || !src) {
        return;
    }
    size_t len = strnlen(src, dst_size - 1U);
    if (len > 0U) {
        memcpy(dst, src, len);
    }
    dst[len] = '\0';
}

static bool net_config_is_valid(const gateway_net_config_t *cfg)
{
    if (!cfg) {
        return false;
    }
    if (cfg->magic != GW_NET_CFG_MAGIC || cfg->version != GW_NET_CFG_VERSION) {
        return false;
    }
    if (cfg->wifi_ssid[sizeof(cfg->wifi_ssid) - 1U] != '\0' ||
        cfg->wifi_pass[sizeof(cfg->wifi_pass) - 1U] != '\0' ||
        cfg->mqtt.uri[sizeof(cfg->mqtt.uri) - 1U] != '\0' ||
        cfg->mqtt.client_id[sizeof(cfg->mqtt.client_id) - 1U] != '\0' ||
        cfg->mqtt.username[sizeof(cfg->mqtt.username) - 1U] != '\0' ||
        cfg->mqtt.password[sizeof(cfg->mqtt.password) - 1U] != '\0') {
        return false;
    }
    return net_config_calc_crc(cfg) == cfg->crc32;
}

static bool net_config_v1_is_valid(const gateway_net_config_v1_t *cfg)
{
    if (!cfg) {
        return false;
    }
    if (cfg->magic != GW_NET_CFG_MAGIC || cfg->version != GW_NET_CFG_VERSION_V1) {
        return false;
    }
    if (cfg->wifi_ssid[sizeof(cfg->wifi_ssid) - 1U] != '\0' ||
        cfg->wifi_pass[sizeof(cfg->wifi_pass) - 1U] != '\0' ||
        cfg->mqtt.uri[sizeof(cfg->mqtt.uri) - 1U] != '\0' ||
        cfg->mqtt.client_id[sizeof(cfg->mqtt.client_id) - 1U] != '\0') {
        return false;
    }
    return net_config_v1_calc_crc(cfg) == cfg->crc32;
}

esp_err_t edge_net_config_load(gateway_net_config_t *out_cfg)
{
    if (!out_cfg) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out_cfg, 0, sizeof(*out_cfg));

    if (!s_cfg_mutex) {
        return ESP_ERR_INVALID_STATE;
    }

    xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
    nvs_handle_t h = 0;
    esp_err_t err = nvs_open(NVS_NS_NET, NVS_READONLY, &h);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        xSemaphoreGive(s_cfg_mutex);
        ESP_LOGI(TAG, "NVS gw_net not found, caller will use compile-time defaults");
        return ESP_ERR_NOT_FOUND;
    }
    if (err != ESP_OK) {
        xSemaphoreGive(s_cfg_mutex);
        return err;
    }

    size_t blob_len = 0U;
    err = nvs_get_blob(h, NVS_KEY_NET_CFG, NULL, &blob_len);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        nvs_close(h);
        xSemaphoreGive(s_cfg_mutex);
        return ESP_ERR_NOT_FOUND;
    }
    if (err != ESP_OK) {
        nvs_close(h);
        xSemaphoreGive(s_cfg_mutex);
        return err;
    }

    if (blob_len == sizeof(gateway_net_config_t)) {
        gateway_net_config_t blob;
        memset(&blob, 0, sizeof(blob));
        size_t rd_len = sizeof(blob);
        err = nvs_get_blob(h, NVS_KEY_NET_CFG, &blob, &rd_len);
        nvs_close(h);
        xSemaphoreGive(s_cfg_mutex);

        if (err != ESP_OK || rd_len != sizeof(blob) || !net_config_is_valid(&blob)) {
            ESP_LOGW(TAG, "NVS gw_net v2 blob invalid (magic=0x%08lx ver=%u), falling back to defaults",
                     (unsigned long)blob.magic, (unsigned)blob.version);
            memset(&blob, 0, sizeof(blob));
            return (err == ESP_OK || err == ESP_ERR_NVS_INVALID_LENGTH) ? ESP_ERR_NOT_FOUND : err;
        }
        *out_cfg = blob;
        memset(&blob, 0, sizeof(blob));
    } else if (blob_len == sizeof(gateway_net_config_v1_t)) {
        gateway_net_config_v1_t v1;
        memset(&v1, 0, sizeof(v1));
        size_t rd_len = sizeof(v1);
        err = nvs_get_blob(h, NVS_KEY_NET_CFG, &v1, &rd_len);
        nvs_close(h);
        xSemaphoreGive(s_cfg_mutex);

        if (err != ESP_OK || rd_len != sizeof(v1) || !net_config_v1_is_valid(&v1)) {
            ESP_LOGW(TAG, "NVS gw_net v1 blob invalid (magic=0x%08lx ver=%u), falling back to defaults",
                     (unsigned long)v1.magic, (unsigned)v1.version);
            memset(&v1, 0, sizeof(v1));
            return (err == ESP_OK || err == ESP_ERR_NVS_INVALID_LENGTH) ? ESP_ERR_NOT_FOUND : err;
        }

        /* Upgrade v1 -> v2 in RAM without writing NVS (avoid unnecessary flash wear) */
        out_cfg->magic    = GW_NET_CFG_MAGIC;
        out_cfg->version  = GW_NET_CFG_VERSION;
        out_cfg->reserved = 0U;
        out_cfg->has_wifi = v1.has_wifi ? 1U : 0U;
        out_cfg->has_mqtt = v1.has_mqtt ? 1U : 0U;
        if (out_cfg->has_wifi) {
            copy_cstr_zero_padded(out_cfg->wifi_ssid, sizeof(out_cfg->wifi_ssid), v1.wifi_ssid);
            copy_cstr_zero_padded(out_cfg->wifi_pass, sizeof(out_cfg->wifi_pass), v1.wifi_pass);
        }
        if (out_cfg->has_mqtt) {
            copy_cstr_zero_padded(out_cfg->mqtt.uri, sizeof(out_cfg->mqtt.uri), v1.mqtt.uri);
            copy_cstr_zero_padded(out_cfg->mqtt.client_id, sizeof(out_cfg->mqtt.client_id), v1.mqtt.client_id);
        }
        out_cfg->crc32 = net_config_calc_crc(out_cfg);
        memset(&v1, 0, sizeof(v1));
        ESP_LOGI(TAG, "Upgraded legacy NVS gw_net v1 (308B) to v2 in RAM");
    } else {
        nvs_close(h);
        xSemaphoreGive(s_cfg_mutex);
        ESP_LOGW(TAG, "NVS gw_net blob size mismatch (%u), ignoring", (unsigned)blob_len);
        return ESP_ERR_NOT_FOUND;
    }

    ESP_LOGI(TAG, "Loaded NVS gw_net: has_wifi=%u ssid=%s has_mqtt=%u uri=%s mqtt_auth=%u",
             (unsigned)out_cfg->has_wifi,
             out_cfg->has_wifi ? out_cfg->wifi_ssid : "<default>",
             (unsigned)out_cfg->has_mqtt,
             out_cfg->has_mqtt ? out_cfg->mqtt.uri : "<default>",
             (unsigned)(out_cfg->has_mqtt && out_cfg->mqtt.username[0] != '\0'));
    return ESP_OK;
}

esp_err_t edge_net_config_save(const gateway_net_config_t *cfg)
{
    if (!cfg) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_cfg_mutex) {
        return ESP_ERR_INVALID_STATE;
    }

    gateway_net_config_t blob;
    memset(&blob, 0, sizeof(blob));
    blob.magic    = GW_NET_CFG_MAGIC;
    blob.version  = GW_NET_CFG_VERSION;
    blob.reserved = 0U;
    blob.has_wifi = cfg->has_wifi ? 1U : 0U;
    blob.has_mqtt = cfg->has_mqtt ? 1U : 0U;
    if (blob.has_wifi) {
        copy_cstr_zero_padded(blob.wifi_ssid, sizeof(blob.wifi_ssid), cfg->wifi_ssid);
        copy_cstr_zero_padded(blob.wifi_pass, sizeof(blob.wifi_pass), cfg->wifi_pass);
    }
    if (blob.has_mqtt) {
        copy_cstr_zero_padded(blob.mqtt.uri, sizeof(blob.mqtt.uri), cfg->mqtt.uri);
        copy_cstr_zero_padded(blob.mqtt.client_id, sizeof(blob.mqtt.client_id), cfg->mqtt.client_id);
        copy_cstr_zero_padded(blob.mqtt.username, sizeof(blob.mqtt.username), cfg->mqtt.username);
        copy_cstr_zero_padded(blob.mqtt.password, sizeof(blob.mqtt.password), cfg->mqtt.password);
    }
    blob.crc32 = net_config_calc_crc(&blob);

    xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
    nvs_handle_t h = 0;
    esp_err_t err = nvs_open(NVS_NS_NET, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        xSemaphoreGive(s_cfg_mutex);
        memset(&blob, 0, sizeof(blob));
        return err;
    }

    gateway_net_config_t existing;
    memset(&existing, 0, sizeof(existing));
    size_t existing_len = sizeof(existing);
    esp_err_t get_err = nvs_get_blob(h, NVS_KEY_NET_CFG, &existing, &existing_len);
    if (get_err == ESP_OK &&
        existing_len == sizeof(blob) &&
        memcmp(&existing, &blob, sizeof(blob)) == 0) {
        nvs_close(h);
        xSemaphoreGive(s_cfg_mutex);
        memset(&existing, 0, sizeof(existing));
        memset(&blob, 0, sizeof(blob));
        return ESP_OK;
    }
    memset(&existing, 0, sizeof(existing));

    err = nvs_set_blob(h, NVS_KEY_NET_CFG, &blob, sizeof(blob));
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    xSemaphoreGive(s_cfg_mutex);

    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Saved NVS gw_net v2: has_wifi=%u ssid=%s has_mqtt=%u uri=%s mqtt_auth=%u",
                 (unsigned)blob.has_wifi,
                 blob.has_wifi ? blob.wifi_ssid : "<default>",
                 (unsigned)blob.has_mqtt,
                 blob.has_mqtt ? blob.mqtt.uri : "<default>",
                 (unsigned)(blob.has_mqtt && blob.mqtt.username[0] != '\0'));
    }
    memset(&blob, 0, sizeof(blob));
    return err;
}

esp_err_t edge_net_config_reset(void)
{
    if (!s_cfg_mutex) {
        return ESP_ERR_INVALID_STATE;
    }

    xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
    nvs_handle_t h = 0;
    esp_err_t err = nvs_open(NVS_NS_NET, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        xSemaphoreGive(s_cfg_mutex);
        return err;
    }

    size_t existing_len = 0;
    esp_err_t probe = nvs_get_blob(h, NVS_KEY_NET_CFG, NULL, &existing_len);
    if (probe == ESP_ERR_NVS_NOT_FOUND) {
        nvs_close(h);
        xSemaphoreGive(s_cfg_mutex);
        return ESP_OK;
    }

    err = nvs_erase_all(h);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    xSemaphoreGive(s_cfg_mutex);

    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Reset NVS gw_net namespace");
    }
    return err;
}
