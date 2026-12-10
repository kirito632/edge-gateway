#include "net_mqtt.h"
#include "net_mqtt_puback_ring.h"
#include "edge_storage.h"
#include "esp_crt_bundle.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_sntp.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "mqtt_client.h"
#include "nvs_flash.h"
#include "sdkconfig.h"
#include <stdio.h>
#include <string.h>
#include <time.h>

static const char *TAG = "net_mqtt";

#define MQTT_CMD_MAX_PAYLOAD 384U
#define SNTP_VALID_EPOCH_MIN 1700000000LL /* 2023-11-14 UTC */

static esp_mqtt_client_handle_t s_mqtt_client = NULL;
static volatile bool s_wifi_started      = false;
static volatile bool s_wifi_connected    = false;
static volatile bool s_mqtt_connected    = false;
static volatile bool s_broker_ack_seen   = false;
static volatile bool s_sim_offline       = false;
static bool          s_sntp_started      = false;
static volatile bool s_sntp_logged       = false;
static char s_broker_uri[128] = {0};
static char s_client_id[64]   = {0};
static char s_ip_str[20]      = "0.0.0.0";

static char              s_cmd_topic[128]     = {0};
static net_mqtt_cmd_cb_t s_cmd_cb             = NULL;

static SemaphoreHandle_t      s_pub_mutex      = NULL;
static SemaphoreHandle_t      s_puback_sem     = NULL;
static portMUX_TYPE           s_puback_lock    = portMUX_INITIALIZER_UNLOCKED;
static int                    s_pending_msg_id = -1;
static net_mqtt_puback_ring_t s_puback_ring;
static esp_err_t              s_puback_result  = ESP_ERR_TIMEOUT;

static void abort_pending_puback(esp_err_t reason)
{
    bool wake = false;
    portENTER_CRITICAL(&s_puback_lock);
    if (s_pending_msg_id >= 0) {
        s_pending_msg_id = -1;
        s_puback_result  = reason;
        wake = true;
    }
    portEXIT_CRITICAL(&s_puback_lock);
    if (wake && s_puback_sem) {
        xSemaphoreGive(s_puback_sem);
    }
}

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
            if (s_cmd_topic[0] != '\0' && s_mqtt_client) {
                int sub_id = esp_mqtt_client_subscribe(s_mqtt_client, s_cmd_topic, 1);
                ESP_LOGI(TAG, "Subscribed cmd topic '%s' (msg_id=%d)", s_cmd_topic, sub_id);
            }
        }
        break;
    case MQTT_EVENT_DISCONNECTED:
        if (s_mqtt_connected) {
            edge_syslog_write(GW_LOG_WARN, "MQTT disconnected");
        }
        s_mqtt_connected  = false;
        s_broker_ack_seen = false;
        abort_pending_puback(ESP_ERR_INVALID_STATE);
        ESP_LOGW(TAG, "MQTT disconnected");
        break;
    case MQTT_EVENT_SUBSCRIBED:
        s_broker_ack_seen = true;
        ESP_LOGI(TAG, "MQTT SUBACK received (msg_id=%d)", event->msg_id);
        break;
    case MQTT_EVENT_PUBLISHED: {
        s_broker_ack_seen = true;
        bool matched = false;
        portENTER_CRITICAL(&s_puback_lock);
        if (s_pending_msg_id >= 0 && event->msg_id == s_pending_msg_id) {
            s_pending_msg_id = -1;
            s_puback_result  = ESP_OK;
            matched = true;
        } else {
            /* Guard against PUBACK arriving before esp_mqtt_client_publish() returns
             * without letting concurrent async QoS1 PUBACKs overwrite each other */
            net_mqtt_puback_ring_record(&s_puback_ring, event->msg_id);
        }
        portEXIT_CRITICAL(&s_puback_lock);
        if (matched && s_puback_sem) {
            xSemaphoreGive(s_puback_sem);
        }
        break;
    }
    case MQTT_EVENT_DATA: {
        if (s_sim_offline || !s_cmd_cb || s_cmd_topic[0] == '\0') {
            break;
        }
        if (event->current_data_offset != 0 || event->data_len != event->total_data_len) {
            ESP_LOGW(TAG, "Ignoring fragmented MQTT payload (total=%d)", event->total_data_len);
            break;
        }
        size_t cmd_topic_len = strlen(s_cmd_topic);
        if (event->topic_len != (int)cmd_topic_len ||
            memcmp(event->topic, s_cmd_topic, cmd_topic_len) != 0) {
            break;
        }
        if (event->data_len <= 0 || (size_t)event->data_len >= MQTT_CMD_MAX_PAYLOAD) {
            ESP_LOGW(TAG, "Ignoring cmd payload with invalid length=%d", event->data_len);
            break;
        }
        char payload_buf[MQTT_CMD_MAX_PAYLOAD];
        memcpy(payload_buf, event->data, (size_t)event->data_len);
        payload_buf[event->data_len] = '\0';
        s_cmd_cb(s_cmd_topic, payload_buf, (size_t)event->data_len);
        break;
    }
    case MQTT_EVENT_ERROR:
        ESP_LOGE(TAG, "MQTT error type=%d", event->error_handle->error_type);
        edge_syslog_writef(GW_LOG_ERROR, "MQTT err type=%d", event->error_handle->error_type);
        abort_pending_puback(ESP_FAIL);
        break;
    default:
        break;
    }
}

static void sntp_time_sync_cb(struct timeval *tv)
{
    (void)tv;
    if (!s_sntp_logged) {
        s_sntp_logged = true;
        int64_t now = (int64_t)time(NULL);
        ESP_LOGI(TAG, "SNTP time synchronized (epoch=%lld)", (long long)now);
        edge_syslog_writef(GW_LOG_INFO, "SNTP synced: %lld", (long long)now);
    }
}

static void start_sntp_once(void)
{
#if CONFIG_GATEWAY_SNTP_ENABLE
    if (s_sntp_started) {
        return;
    }
    const char *server = CONFIG_GATEWAY_SNTP_SERVER;
    if (!server || server[0] == '\0') {
        return;
    }
    esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG(server);
    config.sync_cb = sntp_time_sync_cb;
    esp_err_t err = esp_netif_sntp_init(&config);
    if (err == ESP_OK) {
        s_sntp_started = true;
        ESP_LOGI(TAG, "SNTP started (server=%s)", server);
    } else {
        ESP_LOGW(TAG, "SNTP init failed: %s", esp_err_to_name(err));
    }
#endif
}

static void start_or_reconnect_mqtt(void)
{
    if (s_sim_offline) {
        return;
    }
    if (!s_mqtt_client) {
        bool use_tls = (strncmp(s_broker_uri, "mqtts://", 8) == 0) ||
                       (strncmp(s_broker_uri, "wss://", 6) == 0);
        esp_mqtt_client_config_t mqtt_cfg = {
            .broker.address.uri = s_broker_uri,
            .credentials.client_id = s_client_id,
            .session.keepalive = 30,
            .network.reconnect_timeout_ms = 2000,
        };
        if (use_tls) {
            mqtt_cfg.broker.verification.crt_bundle_attach = esp_crt_bundle_attach;
            ESP_LOGI(TAG, "MQTT TLS enabled: attached ESP x509 certificate bundle");
        }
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
        s_wifi_connected  = false;
        s_mqtt_connected  = false;
        s_broker_ack_seen = false;
        abort_pending_puback(ESP_ERR_INVALID_STATE);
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
        start_sntp_once();
        start_or_reconnect_mqtt();
    }
}

esp_err_t net_mqtt_start(const char *ssid, const char *password,
                         const char *broker_uri, const char *client_id)
{
    if (!ssid || !password || !broker_uri || !client_id) {
        return ESP_ERR_INVALID_ARG;
    }

    if (!s_pub_mutex) {
        s_pub_mutex = xSemaphoreCreateMutex();
    }
    if (!s_puback_sem) {
        s_puback_sem = xSemaphoreCreateBinary();
    }
    if (!s_pub_mutex || !s_puback_sem) {
        return ESP_ERR_NO_MEM;
    }

    portENTER_CRITICAL(&s_puback_lock);
    s_pending_msg_id = -1;
    net_mqtt_puback_ring_reset(&s_puback_ring);
    portEXIT_CRITICAL(&s_puback_lock);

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

bool net_mqtt_has_broker_ack(void)
{
    return net_mqtt_is_connected() && s_broker_ack_seen;
}

bool net_mqtt_is_time_synced(void)
{
    return (int64_t)time(NULL) >= SNTP_VALID_EPOCH_MIN;
}

int64_t net_mqtt_get_epoch_sec(void)
{
    int64_t now = (int64_t)time(NULL);
    return (now >= SNTP_VALID_EPOCH_MIN) ? now : 0;
}

void net_mqtt_set_sim_offline(bool offline)
{
    if (s_sim_offline == offline) {
        return;
    }
    s_sim_offline = offline;
    if (offline) {
        ESP_LOGW(TAG, ">>> SIMULATED NETWORK DISCONNECT ENABLED <<<");
        s_mqtt_connected  = false;
        s_wifi_connected  = false;
        s_broker_ack_seen = false;
        abort_pending_puback(ESP_ERR_INVALID_STATE);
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

esp_err_t net_mqtt_set_cmd_handler(const char *cmd_topic, net_mqtt_cmd_cb_t cb)
{
    if (!cmd_topic || cmd_topic[0] == '\0' || !cb) {
        return ESP_ERR_INVALID_ARG;
    }
    strncpy(s_cmd_topic, cmd_topic, sizeof(s_cmd_topic) - 1);
    s_cmd_topic[sizeof(s_cmd_topic) - 1] = '\0';
    s_cmd_cb = cb;

    if (net_mqtt_is_connected() && s_mqtt_client) {
        int sub_id = esp_mqtt_client_subscribe(s_mqtt_client, s_cmd_topic, 1);
        ESP_LOGI(TAG, "Subscribed cmd topic '%s' (msg_id=%d)", s_cmd_topic, sub_id);
    }
    return ESP_OK;
}

esp_err_t net_mqtt_publish(const char *topic, const char *payload)
{
    if (!topic || !payload) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!net_mqtt_is_connected() || !s_mqtt_client) {
        return ESP_ERR_INVALID_STATE;
    }
    int msg_id = esp_mqtt_client_enqueue(s_mqtt_client, topic, payload, 0, 1, 0, true);
    return (msg_id >= 0) ? ESP_OK : ESP_FAIL;
}

esp_err_t net_mqtt_publish_qos0(const char *topic, const char *payload)
{
    if (!topic || !payload) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!net_mqtt_is_connected() || !s_mqtt_client) {
        return ESP_ERR_INVALID_STATE;
    }
    int msg_id = esp_mqtt_client_enqueue(s_mqtt_client, topic, payload, 0, 0, 0, true);
    return (msg_id >= 0) ? ESP_OK : ESP_FAIL;
}

esp_err_t net_mqtt_publish_qos1_sync(const char *topic, const char *payload, uint32_t timeout_ms)
{
    if (!topic || !payload || timeout_ms == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!net_mqtt_is_connected() || !s_mqtt_client || !s_pub_mutex || !s_puback_sem) {
        return ESP_ERR_INVALID_STATE;
    }

    if (xSemaphoreTake(s_pub_mutex, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    if (!net_mqtt_is_connected()) {
        xSemaphoreGive(s_pub_mutex);
        return ESP_ERR_INVALID_STATE;
    }

    /* Drain any stale signal and reset ring before arming a new in-flight message */
    xSemaphoreTake(s_puback_sem, 0);
    portENTER_CRITICAL(&s_puback_lock);
    s_pending_msg_id = -1;
    net_mqtt_puback_ring_reset(&s_puback_ring);
    s_puback_result  = ESP_ERR_TIMEOUT;
    portEXIT_CRITICAL(&s_puback_lock);

    int msg_id = esp_mqtt_client_publish(s_mqtt_client, topic, payload, 0, 1, 0);
    if (msg_id <= 0) {
        xSemaphoreGive(s_pub_mutex);
        return ESP_FAIL;
    }

    bool already_acked = false;
    portENTER_CRITICAL(&s_puback_lock);
    if (net_mqtt_puback_ring_consume(&s_puback_ring, msg_id)) {
        already_acked   = true;
        s_puback_result = ESP_OK;
    } else {
        s_pending_msg_id = msg_id;
    }
    portEXIT_CRITICAL(&s_puback_lock);

    esp_err_t res = ESP_OK;
    if (!already_acked) {
        if (xSemaphoreTake(s_puback_sem, pdMS_TO_TICKS(timeout_ms)) == pdTRUE) {
            portENTER_CRITICAL(&s_puback_lock);
            res = s_puback_result;
            s_pending_msg_id = -1;
            portEXIT_CRITICAL(&s_puback_lock);
        } else {
            portENTER_CRITICAL(&s_puback_lock);
            s_pending_msg_id = -1;
            portEXIT_CRITICAL(&s_puback_lock);
            res = ESP_ERR_TIMEOUT;
        }
    }

    xSemaphoreGive(s_pub_mutex);
    return res;
}
