#include "net_mqtt.h"
#include "edge_storage.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "mqtt_client.h"
#include "nvs_flash.h"
#include <stdio.h>
#include <string.h>

static const char *TAG = "net_mqtt";

static esp_mqtt_client_handle_t s_mqtt_client = NULL;
static volatile bool s_wifi_started   = false;
static volatile bool s_wifi_connected = false;
static volatile bool s_mqtt_connected = false;
static volatile bool s_sim_offline    = false;
static char s_broker_uri[128] = {0};
static char s_client_id[64]   = {0};
static char s_ip_str[20]      = "0.0.0.0";

static void mqtt_event_handler(void *handler_args, esp_event_base_t base,
                               int32_t event_id, void *event_data)
{
    esp_mqtt_event_handle_t event = (esp_mqtt_event_handle_t)event_data;
    switch ((esp_mqtt_event_id_t)event_id) {
    case MQTT_EVENT_CONNECTED:
        if (!s_sim_offline) {
            s_mqtt_connected = true;
            ESP_LOGI(TAG, "MQTT connected to %s", s_broker_uri);
            edge_syslog_write(GW_LOG_INFO, "MQTT connected");
        }
        break;
    case MQTT_EVENT_DISCONNECTED:
        if (s_mqtt_connected) {
            edge_syslog_write(GW_LOG_WARN, "MQTT disconnected");
        }
        s_mqtt_connected = false;
        ESP_LOGW(TAG, "MQTT disconnected");
        break;
    case MQTT_EVENT_ERROR:
        ESP_LOGE(TAG, "MQTT error type=%d", event->error_handle->error_type);
        edge_syslog_writef(GW_LOG_ERROR, "MQTT err type=%d", event->error_handle->error_type);
        break;
    default:
        break;
    }
}

static void start_or_reconnect_mqtt(void)
{
    if (s_sim_offline) {
        return;
    }
    if (!s_mqtt_client) {
        const esp_mqtt_client_config_t mqtt_cfg = {
            .broker.address.uri = s_broker_uri,
            .credentials.client_id = s_client_id,
            .session.keepalive = 30,
            .network.reconnect_timeout_ms = 2000,
        };
        s_mqtt_client = esp_mqtt_client_init(&mqtt_cfg);
        esp_mqtt_client_register_event(s_mqtt_client, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);
        esp_mqtt_client_start(s_mqtt_client);
    } else if (!s_mqtt_connected) {
        esp_mqtt_client_reconnect(s_mqtt_client);
    }
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        s_wifi_started = true;
        if (!s_sim_offline) {
            esp_wifi_connect();
        }
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        bool was_connected = s_wifi_connected;
        s_wifi_connected = false;
        s_mqtt_connected = false;
        strncpy(s_ip_str, "0.0.0.0", sizeof(s_ip_str) - 1);
        if (was_connected && !s_sim_offline) {
            edge_syslog_write(GW_LOG_WARN, "Wi-Fi lost, retrying");
        }
        if (!s_sim_offline) {
            ESP_LOGW(TAG, "Wi-Fi disconnected, retrying...");
            esp_wifi_connect();
        } else {
            ESP_LOGW(TAG, "Wi-Fi disconnected (SIM OFFLINE active)");
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        snprintf(s_ip_str, sizeof(s_ip_str), IPSTR, IP2STR(&event->ip_info.ip));
        ESP_LOGI(TAG, "Got IP: %s", s_ip_str);
        edge_syslog_writef(GW_LOG_INFO, "Wi-Fi IP %s", s_ip_str);
        s_wifi_connected = true;
        start_or_reconnect_mqtt();
    }
}

esp_err_t net_mqtt_start(const char *ssid, const char *password,
                         const char *broker_uri, const char *client_id)
{
    if (!ssid || !password || !broker_uri || !client_id) {
        return ESP_ERR_INVALID_ARG;
    }

    strncpy(s_broker_uri, broker_uri, sizeof(s_broker_uri) - 1);
    strncpy(s_client_id, client_id, sizeof(s_client_id) - 1);

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL));

    wifi_config_t wifi_cfg = {0};
    strncpy((char *)wifi_cfg.sta.ssid, ssid, sizeof(wifi_cfg.sta.ssid) - 1);
    strncpy((char *)wifi_cfg.sta.password, password, sizeof(wifi_cfg.sta.password) - 1);
    /* Support open networks (such as Wokwi-GUEST) when password is empty */
    wifi_cfg.sta.threshold.authmode = (password[0] == '\0') ? WIFI_AUTH_OPEN : WIFI_AUTH_WPA2_PSK;
    wifi_cfg.sta.pmf_cfg.capable    = true;
    wifi_cfg.sta.pmf_cfg.required   = false;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg));
    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_LOGI(TAG, "Wi-Fi STA started (SSID=%s, auth=%s)",
             ssid, (password[0] == '\0') ? "OPEN" : "WPA2");
    edge_syslog_writef(GW_LOG_INFO, "Wi-Fi start: %s", ssid);
    return ESP_OK;
}

bool net_mqtt_is_wifi_connected(void)
{
    return s_wifi_connected && !s_sim_offline;
}

bool net_mqtt_is_connected(void)
{
    return s_wifi_connected && s_mqtt_connected && !s_sim_offline;
}

void net_mqtt_set_sim_offline(bool offline)
{
    if (s_sim_offline == offline) {
        return;
    }
    s_sim_offline = offline;
    if (offline) {
        ESP_LOGW(TAG, ">>> SIMULATED NETWORK DISCONNECT ENABLED <<<");
        s_mqtt_connected = false;
        s_wifi_connected = false;
        strncpy(s_ip_str, "0.0.0.0", sizeof(s_ip_str) - 1);
        edge_syslog_write(GW_LOG_WARN, "NET: Sim OFFLINE");
        if (s_mqtt_client) {
            esp_mqtt_client_disconnect(s_mqtt_client);
        }
        if (s_wifi_started) {
            esp_wifi_disconnect();
        }
    } else {
        ESP_LOGI(TAG, ">>> SIMULATED NETWORK RECONNECT TRIGGERED <<<");
        edge_syslog_write(GW_LOG_INFO, "NET: Sim ONLINE");
        if (s_wifi_started) {
            esp_wifi_connect();
        }
    }
}

bool net_mqtt_is_sim_offline(void)
{
    return s_sim_offline;
}

void net_mqtt_get_ip_str(char *buf, size_t len)
{
    if (!buf || len == 0) return;
    strncpy(buf, s_ip_str, len - 1);
    buf[len - 1] = '\0';
}

esp_err_t net_mqtt_publish(const char *topic, const char *payload)
{
    if (!net_mqtt_is_connected() || !s_mqtt_client || !topic || !payload) {
        return ESP_ERR_INVALID_STATE;
    }
    int msg_id = esp_mqtt_client_publish(s_mqtt_client, topic, payload, 0, 1, 0);
    return (msg_id >= 0) ? ESP_OK : ESP_FAIL;
}
