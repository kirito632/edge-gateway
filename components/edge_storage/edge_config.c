#include "storage_internal.h"
#include "esp_log.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "edge_config";

#define NVS_NS_CFG      "gw_cfg"
#define NVS_KEY_POLL_MS "poll_ms"
#define NVS_KEY_RELAY   "relay"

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
