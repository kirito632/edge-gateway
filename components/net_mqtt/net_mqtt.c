#include "net_mqtt.h"
#include "net_mqtt_puback_ring.h"
#include "edge_storage.h"
#include "esp_crt_bundle.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_sntp.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "esp_tls_errors.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "mqtt_client.h"
#include "nvs_flash.h"
#include "sdkconfig.h"
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static const char *TAG = "net_mqtt";

#define MQTT_CMD_MAX_PAYLOAD           384U
#define SNTP_VALID_EPOCH_MIN           1700000000LL /* 2023-11-14 UTC */
#define RECFG_DISC_WAIT_TIMEOUT_MS     2000U
#define RECFG_WAIT_SLICE_MS            200U

static esp_mqtt_client_handle_t s_mqtt_client = NULL;
static volatile bool s_wifi_started      = false;
static volatile bool s_wifi_connected    = false;
static volatile bool s_mqtt_connected    = false;
static volatile bool s_broker_ack_seen   = false;
static volatile bool s_sim_offline       = false;
static _Atomic bool  s_uplink_gate_open  = true;
static _Atomic bool  s_switching         = false;
static _Atomic uint32_t s_tx_id          = 0U;
static bool          s_sntp_started      = false;
static volatile bool s_sntp_logged       = false;
static char s_broker_uri[128]    = {0};
static char s_client_id[64]      = {0};
static char s_mqtt_username[65]  = {0};
static char s_mqtt_password[65]  = {0};
static char s_ip_str[20]         = "0.0.0.0";

static char              s_cmd_topic[128]     = {0};
static net_mqtt_cmd_cb_t s_cmd_cb             = NULL;

static SemaphoreHandle_t      s_net_cfg_mutex  = NULL;
static SemaphoreHandle_t      s_wifi_disc_sem  = NULL;
static SemaphoreHandle_t      s_pub_mutex      = NULL;
static SemaphoreHandle_t      s_puback_sem     = NULL;
static portMUX_TYPE           s_puback_lock    = portMUX_INITIALIZER_UNLOCKED;
static portMUX_TYPE           s_diag_lock      = portMUX_INITIALIZER_UNLOCKED;
static int                    s_pending_msg_id = -1;
static net_mqtt_puback_ring_t s_puback_ring;
static esp_err_t              s_puback_result  = ESP_ERR_TIMEOUT;

static bool                   s_wifi_associated  = false;
static bool                   s_suback_received  = false;
static uint8_t                s_last_wifi_reason = 0U;
static net_mqtt_link_err_t    s_last_link_err    = NET_MQTT_ERR_NONE;

static void feed_twdt_if_subscribed(void)
{
    if (esp_task_wdt_status(NULL) == ESP_OK) {
        (void)esp_task_wdt_reset();
    }
}

static net_mqtt_link_err_t map_wifi_reason_to_err(uint8_t reason)
{
    switch (reason) {
    case WIFI_REASON_AUTH_EXPIRE:            /* 2 */
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT: /* 15 */
    case WIFI_REASON_AUTH_FAIL:              /* 202 */
    case WIFI_REASON_HANDSHAKE_TIMEOUT:      /* 204 */
        return NET_MQTT_ERR_WIFI_AUTH_FAILED;
    case WIFI_REASON_NO_AP_FOUND:                       /* 201 */
    case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY: /* 210 */
    case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD: /* 211 */
    case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD:     /* 212 */
        return NET_MQTT_ERR_WIFI_NO_AP_FOUND;
    default:
        return NET_MQTT_ERR_NONE;
    }
}

static net_mqtt_link_err_t map_mqtt_error_to_err(const esp_mqtt_error_codes_t *eh)
{
    if (!eh) {
        return NET_MQTT_ERR_NONE;
    }
    if (eh->error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED) {
        if (eh->connect_return_code == MQTT_CONNECTION_REFUSE_NOT_AUTHORIZED ||
            eh->connect_return_code == MQTT_CONNECTION_REFUSE_BAD_USERNAME) {
            return NET_MQTT_ERR_MQTT_AUTH_FAILED;
        }
        return NET_MQTT_ERR_MQTT_CONNECT_TIMEOUT;
    }
    if (eh->error_type == MQTT_ERROR_TYPE_TCP_TRANSPORT) {
        if (eh->esp_tls_last_esp_err == ESP_ERR_ESP_TLS_CANNOT_RESOLVE_HOSTNAME) {
            return NET_MQTT_ERR_MQTT_DNS_FAILED;
        }
        if (eh->esp_tls_cert_verify_flags != 0 ||
            eh->esp_tls_stack_err != 0 ||
            (eh->esp_tls_last_esp_err >= ESP_ERR_MBEDTLS_CERT_PARTLY_OK &&
             eh->esp_tls_last_esp_err <= ESP_ERR_WOLFSSL_SSL_WRITE_FAILED)) {
            return NET_MQTT_ERR_MQTT_TLS_FAILED;
        }
        return NET_MQTT_ERR_MQTT_CONNECT_TIMEOUT;
    }
    return NET_MQTT_ERR_NONE;
}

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
    (void)base;
    uint32_t evt_tx_id = (uint32_t)(uintptr_t)handler_args;
    if (evt_tx_id != atomic_load_explicit(&s_tx_id, memory_order_acquire)) {
        ESP_LOGD(TAG, "Ignoring stale MQTT event (evt_tx=%lu cur_tx=%lu)",
                 (unsigned long)evt_tx_id,
                 (unsigned long)atomic_load_explicit(&s_tx_id, memory_order_relaxed));
        return;
    }

    esp_mqtt_event_handle_t event = (esp_mqtt_event_handle_t)event_data;
    switch ((esp_mqtt_event_id_t)event_id) {
    case MQTT_EVENT_CONNECTED:
        if (!s_sim_offline && !atomic_load_explicit(&s_switching, memory_order_acquire)) {
            s_mqtt_connected = true;
            ESP_LOGI(TAG, "MQTT connected to %s (tx=%lu, gate=%s)",
                     s_broker_uri, (unsigned long)evt_tx_id,
                     atomic_load_explicit(&s_uplink_gate_open, memory_order_relaxed) ? "open" : "closed");
            edge_syslog_write(GW_LOG_INFO, "MQTT connected");
            if (s_cmd_topic[0] != '\0' && event->client) {
                int sub_id = esp_mqtt_client_subscribe(event->client, s_cmd_topic, 1);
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
        portENTER_CRITICAL(&s_diag_lock);
        s_suback_received = false;
        portEXIT_CRITICAL(&s_diag_lock);
        abort_pending_puback(ESP_ERR_INVALID_STATE);
        ESP_LOGW(TAG, "MQTT disconnected");
        break;
    case MQTT_EVENT_SUBSCRIBED:
        s_broker_ack_seen = true;
        portENTER_CRITICAL(&s_diag_lock);
        s_suback_received = true;
        portEXIT_CRITICAL(&s_diag_lock);
        ESP_LOGI(TAG, "MQTT SUBACK received (msg_id=%d, tx=%lu)", event->msg_id, (unsigned long)evt_tx_id);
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
        if (s_sim_offline ||
            !atomic_load_explicit(&s_uplink_gate_open, memory_order_acquire) ||
            !s_cmd_cb ||
            s_cmd_topic[0] == '\0') {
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
    case MQTT_EVENT_ERROR: {
        net_mqtt_link_err_t mapped = map_mqtt_error_to_err(event->error_handle);
        if (mapped != NET_MQTT_ERR_NONE) {
            portENTER_CRITICAL(&s_diag_lock);
            s_last_link_err = mapped;
            portEXIT_CRITICAL(&s_diag_lock);
        }
        int err_type = event->error_handle ? (int)event->error_handle->error_type : -1;
        ESP_LOGE(TAG, "MQTT error type=%d mapped=%s", err_type, net_mqtt_link_err_to_str(mapped));
        edge_syslog_writef(GW_LOG_ERROR, "MQTT err type=%d", err_type);
        abort_pending_puback(ESP_FAIL);
        break;
    }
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
    if (s_sim_offline || atomic_load_explicit(&s_switching, memory_order_acquire)) {
        return;
    }
    if (!s_net_cfg_mutex || xSemaphoreTake(s_net_cfg_mutex, pdMS_TO_TICKS(500)) != pdTRUE) {
        return;
    }
    if (s_sim_offline || atomic_load_explicit(&s_switching, memory_order_acquire)) {
        xSemaphoreGive(s_net_cfg_mutex);
        return;
    }

    if (!s_mqtt_client) {
        char uri_snap[sizeof(s_broker_uri)];
        char cid_snap[sizeof(s_client_id)];
        char user_snap[sizeof(s_mqtt_username)];
        char pass_snap[sizeof(s_mqtt_password)];
        memcpy(uri_snap, s_broker_uri, sizeof(uri_snap));
        memcpy(cid_snap, s_client_id, sizeof(cid_snap));
        memcpy(user_snap, s_mqtt_username, sizeof(user_snap));
        memcpy(pass_snap, s_mqtt_password, sizeof(pass_snap));
        uint32_t cur_tx_id = atomic_load_explicit(&s_tx_id, memory_order_acquire);

        bool use_tls = (strncmp(uri_snap, "mqtts://", 8) == 0) ||
                       (strncmp(uri_snap, "wss://", 6) == 0);
        esp_mqtt_client_config_t mqtt_cfg = {
            .broker.address.uri = uri_snap,
            .credentials.client_id = cid_snap,
            .session.keepalive = 30,
            .network.reconnect_timeout_ms = 2000,
        };
        if (user_snap[0] != '\0') {
            mqtt_cfg.credentials.username = user_snap;
        }
        if (pass_snap[0] != '\0') {
            mqtt_cfg.credentials.authentication.password = pass_snap;
        }
        if (use_tls) {
            mqtt_cfg.broker.verification.crt_bundle_attach = esp_crt_bundle_attach;
            ESP_LOGI(TAG, "MQTT TLS enabled: attached ESP x509 certificate bundle");
        }
        s_mqtt_client = esp_mqtt_client_init(&mqtt_cfg);
        memset(pass_snap, 0, sizeof(pass_snap));
        if (s_mqtt_client) {
            esp_mqtt_client_register_event(s_mqtt_client, ESP_EVENT_ANY_ID,
                                           mqtt_event_handler, (void *)(uintptr_t)cur_tx_id);
            esp_mqtt_client_start(s_mqtt_client);
        } else {
            ESP_LOGE(TAG, "esp_mqtt_client_init failed for %s", uri_snap);
        }
    } else if (!s_mqtt_connected) {
        esp_mqtt_client_reconnect(s_mqtt_client);
    }
    xSemaphoreGive(s_net_cfg_mutex);
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    (void)arg;
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        s_wifi_started = true;
        if (!s_sim_offline && !atomic_load_explicit(&s_switching, memory_order_acquire)) {
            esp_wifi_connect();
        }
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_CONNECTED) {
        portENTER_CRITICAL(&s_diag_lock);
        s_wifi_associated = true;
        portEXIT_CRITICAL(&s_diag_lock);
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *disc =
            (const wifi_event_sta_disconnected_t *)event_data;
        uint8_t reason = disc ? disc->reason : 0U;
        bool switching = atomic_load_explicit(&s_switching, memory_order_acquire);

        bool was_connected = s_wifi_connected;
        s_wifi_connected  = false;
        s_mqtt_connected  = false;
        s_broker_ack_seen = false;
        abort_pending_puback(ESP_ERR_INVALID_STATE);
        strncpy(s_ip_str, "0.0.0.0", sizeof(s_ip_str) - 1);

        portENTER_CRITICAL(&s_diag_lock);
        s_wifi_associated  = false;
        s_suback_received  = false;
        s_last_wifi_reason = reason;
        if (!switching) {
            net_mqtt_link_err_t mapped = map_wifi_reason_to_err(reason);
            if (mapped != NET_MQTT_ERR_NONE) {
                s_last_link_err = mapped;
            }
        }
        portEXIT_CRITICAL(&s_diag_lock);

        if (switching) {
            ESP_LOGI(TAG, "Wi-Fi disconnected during switchover (reason=%u)", (unsigned)reason);
            if (s_wifi_disc_sem) {
                xSemaphoreGive(s_wifi_disc_sem);
            }
        } else if (!s_sim_offline) {
            if (was_connected) {
                edge_syslog_write(GW_LOG_WARN, "Wi-Fi lost, retrying");
            }
            ESP_LOGW(TAG, "Wi-Fi disconnected (reason=%u), retrying...", (unsigned)reason);
            esp_wifi_connect();
        } else {
            ESP_LOGW(TAG, "Wi-Fi disconnected (SIM OFFLINE active, reason=%u)", (unsigned)reason);
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        if (atomic_load_explicit(&s_switching, memory_order_acquire)) {
            ESP_LOGD(TAG, "Ignoring stale GOT_IP during switchover");
            return;
        }
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        snprintf(s_ip_str, sizeof(s_ip_str), IPSTR, IP2STR(&event->ip_info.ip));
        ESP_LOGI(TAG, "Got IP: %s", s_ip_str);
        edge_syslog_writef(GW_LOG_INFO, "Wi-Fi IP %s", s_ip_str);
        s_wifi_connected = true;
        start_sntp_once();
        start_or_reconnect_mqtt();
    }
}

esp_err_t net_mqtt_start_ex(const char *ssid, const char *password,
                            const char *broker_uri, const char *client_id,
                            const char *mqtt_username, const char *mqtt_password)
{
    if (!ssid || !password || !broker_uri || !client_id) {
        return ESP_ERR_INVALID_ARG;
    }

    if (!s_net_cfg_mutex) {
        s_net_cfg_mutex = xSemaphoreCreateMutex();
    }
    if (!s_wifi_disc_sem) {
        s_wifi_disc_sem = xSemaphoreCreateBinary();
    }
    if (!s_pub_mutex) {
        s_pub_mutex = xSemaphoreCreateMutex();
    }
    if (!s_puback_sem) {
        s_puback_sem = xSemaphoreCreateBinary();
    }
    if (!s_net_cfg_mutex || !s_wifi_disc_sem || !s_pub_mutex || !s_puback_sem) {
        return ESP_ERR_NO_MEM;
    }

    portENTER_CRITICAL(&s_puback_lock);
    s_pending_msg_id = -1;
    net_mqtt_puback_ring_reset(&s_puback_ring);
    portEXIT_CRITICAL(&s_puback_lock);

    atomic_store_explicit(&s_uplink_gate_open, true, memory_order_release);
    atomic_store_explicit(&s_switching, false, memory_order_release);
    atomic_store_explicit(&s_tx_id, 0U, memory_order_release);

    portENTER_CRITICAL(&s_diag_lock);
    s_wifi_associated  = false;
    s_suback_received  = false;
    s_last_wifi_reason = 0U;
    s_last_link_err    = NET_MQTT_ERR_NONE;
    portEXIT_CRITICAL(&s_diag_lock);

    strncpy(s_broker_uri, broker_uri, sizeof(s_broker_uri) - 1);
    s_broker_uri[sizeof(s_broker_uri) - 1] = '\0';
    strncpy(s_client_id, client_id, sizeof(s_client_id) - 1);
    s_client_id[sizeof(s_client_id) - 1] = '\0';
    memset(s_mqtt_username, 0, sizeof(s_mqtt_username));
    memset(s_mqtt_password, 0, sizeof(s_mqtt_password));
    if (mqtt_username && mqtt_username[0] != '\0') {
        strncpy(s_mqtt_username, mqtt_username, sizeof(s_mqtt_username) - 1);
    }
    if (mqtt_password && mqtt_password[0] != '\0') {
        strncpy(s_mqtt_password, mqtt_password, sizeof(s_mqtt_password) - 1);
    }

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
    /* Keep Wi-Fi credentials strictly in RAM; NVS "gw_net" is the sole persistent source of truth */
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));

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

    ESP_LOGI(TAG, "Wi-Fi STA started (SSID=%s, auth=%s, mqtt_auth=%s, storage=RAM)",
             ssid, (password[0] == '\0') ? "OPEN" : "WPA2",
             (s_mqtt_username[0] != '\0') ? "YES" : "NO");
    edge_syslog_writef(GW_LOG_INFO, "Wi-Fi start: %s", ssid);
    return ESP_OK;
}

esp_err_t net_mqtt_start(const char *ssid, const char *password,
                         const char *broker_uri, const char *client_id)
{
    return net_mqtt_start_ex(ssid, password, broker_uri, client_id, "", "");
}

bool net_mqtt_is_wifi_connected(void)
{
    return s_wifi_connected && !s_sim_offline;
}

bool net_mqtt_is_connected(void)
{
    return s_wifi_connected && s_mqtt_connected && !s_sim_offline &&
           atomic_load_explicit(&s_uplink_gate_open, memory_order_acquire);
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
    if (!net_mqtt_is_connected() || !s_net_cfg_mutex) {
        return ESP_ERR_INVALID_STATE;
    }
    if (xSemaphoreTake(s_net_cfg_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t res = ESP_ERR_INVALID_STATE;
    if (net_mqtt_is_connected() && s_mqtt_client) {
        int msg_id = esp_mqtt_client_enqueue(s_mqtt_client, topic, payload, 0, 1, 0, true);
        res = (msg_id >= 0) ? ESP_OK : ESP_FAIL;
    }
    xSemaphoreGive(s_net_cfg_mutex);
    return res;
}

esp_err_t net_mqtt_publish_qos0(const char *topic, const char *payload)
{
    if (!topic || !payload) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!net_mqtt_is_connected() || !s_net_cfg_mutex) {
        return ESP_ERR_INVALID_STATE;
    }
    if (xSemaphoreTake(s_net_cfg_mutex, pdMS_TO_TICKS(50)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t res = ESP_ERR_INVALID_STATE;
    if (net_mqtt_is_connected() && s_mqtt_client) {
        int msg_id = esp_mqtt_client_enqueue(s_mqtt_client, topic, payload, 0, 0, 0, true);
        res = (msg_id >= 0) ? ESP_OK : ESP_FAIL;
    }
    xSemaphoreGive(s_net_cfg_mutex);
    return res;
}

esp_err_t net_mqtt_publish_qos1_sync(const char *topic, const char *payload, uint32_t timeout_ms)
{
    if (!topic || !payload || timeout_ms == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!net_mqtt_is_connected() || !s_pub_mutex || !s_puback_sem) {
        return ESP_ERR_INVALID_STATE;
    }

    if (xSemaphoreTake(s_pub_mutex, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    if (!net_mqtt_is_connected() || !s_mqtt_client) {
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

void net_mqtt_set_uplink_gate(bool open)
{
    bool prev = atomic_exchange_explicit(&s_uplink_gate_open, open, memory_order_acq_rel);
    if (prev == open) {
        return;
    }
    if (!open) {
        abort_pending_puback(ESP_ERR_INVALID_STATE);
        ESP_LOGI(TAG, "Uplink gate CLOSED (telemetry/backfill routed to Flash cache)");
    } else {
        ESP_LOGI(TAG, "Uplink gate OPENED");
    }
}

bool net_mqtt_is_uplink_gate_open(void)
{
    return atomic_load_explicit(&s_uplink_gate_open, memory_order_acquire);
}

esp_err_t net_mqtt_reconfigure_ex(const char *ssid, const char *password,
                                  const char *broker_uri, const char *client_id,
                                  const char *mqtt_username, const char *mqtt_password,
                                  uint32_t tx_id)
{
    if (!ssid || !password || !broker_uri || !client_id ||
        ssid[0] == '\0' || broker_uri[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_wifi_started || !s_net_cfg_mutex || !s_wifi_disc_sem || !s_pub_mutex) {
        return ESP_ERR_INVALID_STATE;
    }

    /* Step 1: Suppress automatic Wi-Fi reconnect during explicit switchover */
    atomic_store_explicit(&s_switching, true, memory_order_release);
    abort_pending_puback(ESP_ERR_INVALID_STATE);

    /* Step 2: Detach & destroy old MQTT client in task context (never inside event callback) */
    while (xSemaphoreTake(s_pub_mutex, pdMS_TO_TICKS(RECFG_WAIT_SLICE_MS)) != pdTRUE) {
        feed_twdt_if_subscribed();
    }
    while (xSemaphoreTake(s_net_cfg_mutex, pdMS_TO_TICKS(RECFG_WAIT_SLICE_MS)) != pdTRUE) {
        feed_twdt_if_subscribed();
    }
    esp_mqtt_client_handle_t old_client = s_mqtt_client;
    s_mqtt_client     = NULL;
    s_mqtt_connected  = false;
    s_broker_ack_seen = false;
    xSemaphoreGive(s_net_cfg_mutex);
    xSemaphoreGive(s_pub_mutex);

    if (old_client) {
        (void)esp_mqtt_client_stop(old_client);
        feed_twdt_if_subscribed();
        (void)esp_mqtt_client_destroy(old_client);
        feed_twdt_if_subscribed();
    }

    /* Step 3: Disconnect Wi-Fi and wait for active DISCONNECTED event to be consumed */
    xSemaphoreTake(s_wifi_disc_sem, 0);
    bool need_disc_wait = false;
    portENTER_CRITICAL(&s_diag_lock);
    need_disc_wait = s_wifi_connected || s_wifi_associated;
    portEXIT_CRITICAL(&s_diag_lock);

    if (need_disc_wait) {
        esp_err_t disc_err = esp_wifi_disconnect();
        if (disc_err == ESP_OK) {
            uint32_t waited_ms = 0U;
            while (waited_ms < RECFG_DISC_WAIT_TIMEOUT_MS) {
                if (xSemaphoreTake(s_wifi_disc_sem, pdMS_TO_TICKS(RECFG_WAIT_SLICE_MS)) == pdTRUE) {
                    break;
                }
                waited_ms += RECFG_WAIT_SLICE_MS;
                feed_twdt_if_subscribed();
            }
        }
    }

    /* Step 4: Atomically update config snapshot + tx_id and apply Wi-Fi RAM config */
    while (xSemaphoreTake(s_net_cfg_mutex, pdMS_TO_TICKS(RECFG_WAIT_SLICE_MS)) != pdTRUE) {
        feed_twdt_if_subscribed();
    }

    strncpy(s_broker_uri, broker_uri, sizeof(s_broker_uri) - 1);
    s_broker_uri[sizeof(s_broker_uri) - 1] = '\0';
    strncpy(s_client_id, client_id, sizeof(s_client_id) - 1);
    s_client_id[sizeof(s_client_id) - 1] = '\0';
    memset(s_mqtt_username, 0, sizeof(s_mqtt_username));
    memset(s_mqtt_password, 0, sizeof(s_mqtt_password));
    if (mqtt_username && mqtt_username[0] != '\0') {
        strncpy(s_mqtt_username, mqtt_username, sizeof(s_mqtt_username) - 1);
    }
    if (mqtt_password && mqtt_password[0] != '\0') {
        strncpy(s_mqtt_password, mqtt_password, sizeof(s_mqtt_password) - 1);
    }
    strncpy(s_ip_str, "0.0.0.0", sizeof(s_ip_str) - 1);
    s_ip_str[sizeof(s_ip_str) - 1] = '\0';

    s_wifi_connected  = false;
    s_mqtt_connected  = false;
    s_broker_ack_seen = false;
    atomic_store_explicit(&s_tx_id, tx_id, memory_order_release);

    portENTER_CRITICAL(&s_diag_lock);
    s_wifi_associated  = false;
    s_suback_received  = false;
    s_last_wifi_reason = 0U;
    s_last_link_err    = NET_MQTT_ERR_NONE;
    portEXIT_CRITICAL(&s_diag_lock);

    wifi_config_t wifi_cfg = {0};
    strncpy((char *)wifi_cfg.sta.ssid, ssid, sizeof(wifi_cfg.sta.ssid) - 1);
    strncpy((char *)wifi_cfg.sta.password, password, sizeof(wifi_cfg.sta.password) - 1);
    wifi_cfg.sta.threshold.authmode = (password[0] == '\0') ? WIFI_AUTH_OPEN : WIFI_AUTH_WPA2_PSK;
    wifi_cfg.sta.pmf_cfg.capable    = true;
    wifi_cfg.sta.pmf_cfg.required   = false;

    esp_err_t cfg_err = esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg);
    xSemaphoreGive(s_net_cfg_mutex);

    /* Step 5: Re-enable normal event flow and initiate connection */
    atomic_store_explicit(&s_switching, false, memory_order_release);
    if (cfg_err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_set_config failed during reconfigure: %s", esp_err_to_name(cfg_err));
        return cfg_err;
    }

    ESP_LOGI(TAG, "Reconfigured network (tx=%lu, SSID=%s, auth=%s, broker=%s, mqtt_auth=%s)",
             (unsigned long)tx_id, ssid, (password[0] == '\0') ? "OPEN" : "WPA2",
             s_broker_uri, (s_mqtt_username[0] != '\0') ? "YES" : "NO");
    edge_syslog_writef(GW_LOG_INFO, "Net recfg tx=%lu: %s", (unsigned long)tx_id, ssid);

    if (!s_sim_offline) {
        esp_err_t conn_err = esp_wifi_connect();
        if (conn_err != ESP_OK) {
            ESP_LOGW(TAG, "esp_wifi_connect returned %s during reconfigure", esp_err_to_name(conn_err));
            return conn_err;
        }
    }
    return ESP_OK;
}

esp_err_t net_mqtt_reconfigure(const char *ssid, const char *password,
                               const char *broker_uri, const char *client_id,
                               uint32_t tx_id)
{
    return net_mqtt_reconfigure_ex(ssid, password, broker_uri, client_id, "", "", tx_id);
}

void net_mqtt_get_link_diag(net_mqtt_link_diag_t *out_diag)
{
    if (!out_diag) {
        return;
    }
    memset(out_diag, 0, sizeof(*out_diag));
    out_diag->tx_id            = atomic_load_explicit(&s_tx_id, memory_order_acquire);
    out_diag->got_ip           = s_wifi_connected;
    out_diag->mqtt_connected   = s_mqtt_connected;
    out_diag->uplink_gate_open = atomic_load_explicit(&s_uplink_gate_open, memory_order_acquire);

    portENTER_CRITICAL(&s_diag_lock);
    out_diag->wifi_associated  = s_wifi_associated;
    out_diag->suback_received  = s_suback_received;
    out_diag->last_wifi_reason = s_last_wifi_reason;
    out_diag->last_err         = s_last_link_err;
    portEXIT_CRITICAL(&s_diag_lock);
}

const char *net_mqtt_link_err_to_str(net_mqtt_link_err_t err)
{
    switch (err) {
    case NET_MQTT_ERR_NONE:                 return "NONE";
    case NET_MQTT_ERR_WIFI_AUTH_FAILED:     return "WIFI_AUTH_FAILED";
    case NET_MQTT_ERR_WIFI_NO_AP_FOUND:     return "WIFI_NO_AP_FOUND";
    case NET_MQTT_ERR_WIFI_CONNECT_TIMEOUT: return "WIFI_CONNECT_TIMEOUT";
    case NET_MQTT_ERR_DHCP_TIMEOUT:         return "DHCP_TIMEOUT";
    case NET_MQTT_ERR_MQTT_DNS_FAILED:      return "MQTT_DNS_FAILED";
    case NET_MQTT_ERR_MQTT_CONNECT_TIMEOUT: return "MQTT_CONNECT_TIMEOUT";
    case NET_MQTT_ERR_MQTT_TLS_FAILED:      return "MQTT_TLS_FAILED";
    case NET_MQTT_ERR_MQTT_AUTH_FAILED:     return "MQTT_AUTH_FAILED";
    default:                                return "UNKNOWN";
    }
}
