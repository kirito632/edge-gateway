#include "prov_worker.h"

#include <stdatomic.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "sdkconfig.h"

#include "edge_ota.h"
#include "edge_storage.h"
#include "net_mqtt.h"

static const char *TAG = "prov_worker";

#define PROV_WORKER_QUEUE_DEPTH  4U
#define PROV_WORKER_STACK_BYTES  5120U
#define PROV_WORKER_PRIORITY     4
#define PROV_POLL_SLICE_MS       200U

#ifdef CONFIG_GATEWAY_PROV_TRIAL_TIMEOUT_S
#define PROV_TRIAL_TIMEOUT_MS    ((uint32_t)CONFIG_GATEWAY_PROV_TRIAL_TIMEOUT_S * 1000U)
#else
#define PROV_TRIAL_TIMEOUT_MS    25000U
#endif

#ifdef CONFIG_GATEWAY_PROV_RECOVER_TIMEOUT_S
#define PROV_RECOVER_TIMEOUT_MS  ((uint32_t)CONFIG_GATEWAY_PROV_RECOVER_TIMEOUT_S * 1000U)
#else
#define PROV_RECOVER_TIMEOUT_MS  20000U
#endif

typedef enum {
    PROV_EV_SUBMIT = 1,
    PROV_EV_OPEN_PHYSICAL_WINDOW = 2,
    PROV_EV_NET_RESET = 3,
} prov_ev_type_t;

typedef struct {
    prov_ev_type_t    type;
    ble_prov_req_t    req;
    uint16_t          conn_handle;
    uint32_t          conn_gen;
    ble_window_type_t window_type;
} prov_event_t;

static QueueHandle_t        s_prov_queue     = NULL;
static TaskHandle_t         s_prov_task      = NULL;
static prov_txn_t           s_txn;
static prov_net_snapshot_t  s_active_cfg;
static atomic_int           s_atomic_state   = ATOMIC_VAR_INIT((int)PROV_STATE_IDLE);
static atomic_uint_fast32_t s_reset_tx_seq   = ATOMIC_VAR_INIT(100000U);

static uint64_t now_ms(void)
{
    return (uint64_t)(esp_timer_get_time() / 1000LL);
}

static void sync_atomic_state(void)
{
    atomic_store(&s_atomic_state, (int)s_txn.state);
}

static prov_window_type_t map_window_type(ble_window_type_t w)
{
    switch (w) {
        case BLE_WINDOW_REMOTE:   return PROV_WINDOW_REMOTE;
        case BLE_WINDOW_PHYSICAL: return PROV_WINDOW_PHYSICAL;
        case BLE_WINDOW_NONE:
        default:                  return PROV_WINDOW_NONE;
    }
}

static prov_err_t map_link_err(net_mqtt_link_err_t err)
{
    switch (err) {
        case NET_MQTT_ERR_WIFI_AUTH_FAILED:     return PROV_ERR_WIFI_AUTH_FAILED;
        case NET_MQTT_ERR_WIFI_NO_AP_FOUND:     return PROV_ERR_WIFI_NO_AP_FOUND;
        case NET_MQTT_ERR_WIFI_CONNECT_TIMEOUT: return PROV_ERR_WIFI_CONNECT_TIMEOUT;
        case NET_MQTT_ERR_DHCP_TIMEOUT:         return PROV_ERR_DHCP_TIMEOUT;
        case NET_MQTT_ERR_MQTT_DNS_FAILED:      return PROV_ERR_MQTT_DNS_FAILED;
        case NET_MQTT_ERR_MQTT_CONNECT_TIMEOUT: return PROV_ERR_MQTT_CONNECT_TIMEOUT;
        case NET_MQTT_ERR_MQTT_TLS_FAILED:      return PROV_ERR_MQTT_TLS_FAILED;
        case NET_MQTT_ERR_MQTT_AUTH_FAILED:     return PROV_ERR_MQTT_AUTH_FAILED;
        case NET_MQTT_ERR_NONE:
        default:                                return PROV_ERR_NONE;
    }
}

static void push_prov_status_notify(uint16_t conn_handle, uint32_t conn_gen)
{
    uint16_t mtu = ble_gateway_get_att_mtu(conn_handle);
    char buf[BLE_GW_PROV_STATUS_MAX_LEN + 1U];
    size_t len = 0U;
    bool degraded = false;

    if (prov_txn_format_status_json(&s_txn, mtu, buf, sizeof(buf), &len, &degraded)) {
        (void)ble_gateway_send_prov_status(conn_handle, conn_gen, buf, len);
    }
}

static esp_err_t save_snapshot_to_nvs(const prov_net_snapshot_t *snap)
{
    gateway_net_config_t net_cfg;
    memset(&net_cfg, 0, sizeof(net_cfg));

    net_cfg.has_wifi = snap->has_wifi ? 1U : 0U;
    net_cfg.has_mqtt = snap->has_mqtt ? 1U : 0U;
    strncpy(net_cfg.wifi_ssid, snap->ssid, sizeof(net_cfg.wifi_ssid) - 1U);
    strncpy(net_cfg.wifi_pass, snap->pass, sizeof(net_cfg.wifi_pass) - 1U);
    strncpy(net_cfg.mqtt.uri, snap->mqtt_uri, sizeof(net_cfg.mqtt.uri) - 1U);
    strncpy(net_cfg.mqtt.client_id, snap->mqtt_client_id, sizeof(net_cfg.mqtt.client_id) - 1U);
    strncpy(net_cfg.mqtt.username, snap->mqtt_username, sizeof(net_cfg.mqtt.username) - 1U);
    strncpy(net_cfg.mqtt.password, snap->mqtt_password, sizeof(net_cfg.mqtt.password) - 1U);

    esp_err_t err = edge_net_config_save(&net_cfg);
    memset(&net_cfg, 0, sizeof(net_cfg));
    return err;
}

static void run_recovery_loop(uint16_t conn_handle, uint32_t conn_gen)
{
    if (!prov_txn_start_recovery(&s_txn, now_ms())) {
        net_mqtt_set_uplink_gate(true);
        sync_atomic_state();
        push_prov_status_notify(conn_handle, conn_gen);
        return;
    }
    sync_atomic_state();
    push_prov_status_notify(conn_handle, conn_gen);

    ESP_LOGW(TAG, "Provisioning rollback -> RECOVERING old config (tx_id=%lu)",
             (unsigned long)s_txn.tx_id);
    edge_syslog_write(GW_LOG_WARN, "PROV rollback -> recovering");

    (void)net_mqtt_reconfigure_ex(s_txn.old_cfg.ssid,
                                  s_txn.old_cfg.pass,
                                  s_txn.old_cfg.mqtt_uri,
                                  s_txn.old_cfg.mqtt_client_id,
                                  s_txn.old_cfg.mqtt_username,
                                  s_txn.old_cfg.mqtt_password,
                                  s_txn.tx_id);

    while (s_txn.state == PROV_STATE_RECOVERING) {
        if (net_mqtt_is_sim_offline()) {
            /* RAM Wi-Fi/MQTT config was already restored to old_cfg above; exit fast without 20s wait */
            s_txn.state                = PROV_STATE_IDLE;
            s_txn.last_result          = PROV_RESULT_FAILED;
            s_txn.last_err             = s_txn.fail_err;
            s_txn.last_recovered       = false;
            s_txn.has_recovery_outcome = true;
            sync_atomic_state();
            break;
        }
        esp_task_wdt_reset();
        vTaskDelay(pdMS_TO_TICKS(PROV_POLL_SLICE_MS));
        esp_task_wdt_reset();

        net_mqtt_link_diag_t raw;
        net_mqtt_get_link_diag(&raw);
        prov_link_diag_t diag = {
            .tx_id           = raw.tx_id,
            .wifi_associated = raw.wifi_associated,
            .got_ip          = raw.got_ip,
            .mqtt_connected  = raw.mqtt_connected,
            .suback_received = raw.suback_received,
            .link_err        = map_link_err(raw.last_err),
        };

        prov_action_t act = prov_txn_on_link_update(&s_txn, &diag, now_ms(),
                                                    PROV_TRIAL_TIMEOUT_MS,
                                                    PROV_RECOVER_TIMEOUT_MS);
        sync_atomic_state();
        if (act == PROV_ACTION_FINISH_OPEN_GATE) {
            break;
        }
    }

    net_mqtt_set_uplink_gate(true);
    sync_atomic_state();
    push_prov_status_notify(conn_handle, conn_gen);
    ESP_LOGW(TAG, "Provisioning failed (%s), recovered=%d",
             prov_txn_err_to_str(s_txn.last_err), s_txn.last_recovered ? 1 : 0);
}

static void handle_prov_submit(const prov_event_t *ev)
{
    prov_precond_t precond = {
        .window_type        = map_window_type(ev->window_type),
        .ota_pending_verify = edge_ota_is_pending_verify(),
        .ota_in_progress    = (edge_ota_get_state() != EDGE_OTA_STATE_IDLE),
        .sim_offline        = net_mqtt_is_sim_offline(),
    };

    prov_err_t berr = prov_txn_begin(&s_txn, &ev->req, &precond, &s_active_cfg, now_ms());
    sync_atomic_state();
    if (berr != PROV_ERR_NONE) {
        ESP_LOGW(TAG, "Provisioning rejected: %s", prov_txn_err_to_str(berr));
        edge_syslog_writef(GW_LOG_WARN, "PROV rejected: %s", prov_txn_err_to_str(berr));
        push_prov_status_notify(ev->conn_handle, ev->conn_gen);
        return;
    }

    /* Path A: PHYSICAL window force_save -> commit NVS directly and switch */
    if (s_txn.state == PROV_STATE_FORCE_COMMIT) {
        ESP_LOGW(TAG, "Provisioning FORCE_COMMIT (tx_id=%lu, ssid=%s)",
                 (unsigned long)s_txn.tx_id, s_txn.target_cfg.ssid);
        esp_err_t serr = save_snapshot_to_nvs(&s_txn.target_cfg);
        (void)prov_txn_on_commit_result(&s_txn, serr == ESP_OK);
        sync_atomic_state();
        if (serr == ESP_OK) {
            s_active_cfg = s_txn.target_cfg;
            (void)net_mqtt_reconfigure_ex(s_active_cfg.ssid,
                                          s_active_cfg.pass,
                                          s_active_cfg.mqtt_uri,
                                          s_active_cfg.mqtt_client_id,
                                          s_active_cfg.mqtt_username,
                                          s_active_cfg.mqtt_password,
                                          s_txn.tx_id);
            net_mqtt_set_uplink_gate(true);
            edge_syslog_write(GW_LOG_WARN, "PROV force_save applied");
        } else {
            edge_syslog_write(GW_LOG_ERROR, "PROV force_save NVS failed");
        }
        push_prov_status_notify(ev->conn_handle, ev->conn_gen);
        return;
    }

    /* Path B: Two-phase verified trial connect */
    ESP_LOGI(TAG, "Provisioning TRIAL_CONNECTING (tx_id=%lu, ssid=%s, broker=%s)",
             (unsigned long)s_txn.tx_id, s_txn.target_cfg.ssid, s_txn.target_cfg.mqtt_uri);
    edge_syslog_writef(GW_LOG_INFO, "PROV trial tx=%lu", (unsigned long)s_txn.tx_id);
    push_prov_status_notify(ev->conn_handle, ev->conn_gen);

    /* Close uplink gate so offline Flash cache is never acked/leaked to unverified broker */
    net_mqtt_set_uplink_gate(false);

    esp_err_t rerr = net_mqtt_reconfigure_ex(s_txn.target_cfg.ssid,
                                             s_txn.target_cfg.pass,
                                             s_txn.target_cfg.mqtt_uri,
                                             s_txn.target_cfg.mqtt_client_id,
                                             s_txn.target_cfg.mqtt_username,
                                             s_txn.target_cfg.mqtt_password,
                                             s_txn.tx_id);
    if (rerr != ESP_OK) {
        ESP_LOGW(TAG, "net_mqtt_reconfigure returned %s, rolling back", esp_err_to_name(rerr));
        s_txn.fail_err = PROV_ERR_WIFI_CONNECT_TIMEOUT;
        s_txn.state    = PROV_STATE_ROLLBACK;
        sync_atomic_state();
        run_recovery_loop(ev->conn_handle, ev->conn_gen);
        return;
    }

    prov_action_t act = PROV_ACTION_NONE;
    while (s_txn.state == PROV_STATE_TRIAL_CONNECTING) {
        if (net_mqtt_is_sim_offline()) {
            ESP_LOGW(TAG, "Simulated offline enabled during trial; rolling back RAM config");
            s_txn.fail_err = PROV_ERR_SIM_OFFLINE;
            s_txn.state    = PROV_STATE_ROLLBACK;
            sync_atomic_state();
            act = PROV_ACTION_START_ROLLBACK;
            break;
        }
        esp_task_wdt_reset();
        vTaskDelay(pdMS_TO_TICKS(PROV_POLL_SLICE_MS));
        esp_task_wdt_reset();

        net_mqtt_link_diag_t raw;
        net_mqtt_get_link_diag(&raw);
        prov_link_diag_t diag = {
            .tx_id           = raw.tx_id,
            .wifi_associated = raw.wifi_associated,
            .got_ip          = raw.got_ip,
            .mqtt_connected  = raw.mqtt_connected,
            .suback_received = raw.suback_received,
            .link_err        = map_link_err(raw.last_err),
        };

        act = prov_txn_on_link_update(&s_txn, &diag, now_ms(),
                                      PROV_TRIAL_TIMEOUT_MS,
                                      PROV_RECOVER_TIMEOUT_MS);
        sync_atomic_state();
        if (act != PROV_ACTION_NONE) {
            break;
        }
    }

    if (act == PROV_ACTION_COMMIT_NVS) {
        esp_err_t serr = save_snapshot_to_nvs(&s_txn.target_cfg);
        prov_action_t cact = prov_txn_on_commit_result(&s_txn, serr == ESP_OK);
        sync_atomic_state();
        if (cact == PROV_ACTION_FINISH_OPEN_GATE) {
            s_active_cfg = s_txn.target_cfg;
            net_mqtt_set_uplink_gate(true);
            push_prov_status_notify(ev->conn_handle, ev->conn_gen);
            ESP_LOGI(TAG, "Provisioning APPLIED (tx_id=%lu)", (unsigned long)s_txn.tx_id);
            edge_syslog_write(GW_LOG_INFO, "PROV applied & saved");
            return;
        }
        /* NVS commit failed -> rollback to old config */
        run_recovery_loop(ev->conn_handle, ev->conn_gen);
        return;
    }

    if (act == PROV_ACTION_START_ROLLBACK) {
        run_recovery_loop(ev->conn_handle, ev->conn_gen);
        return;
    }

    /* Defensive fallback */
    net_mqtt_set_uplink_gate(true);
    sync_atomic_state();
}

static void handle_net_reset(void)
{
    if (prov_txn_is_active(&s_txn)) {
        ESP_LOGW(TAG, "net_reset ignored while provisioning active");
        return;
    }

    esp_err_t err = edge_net_config_reset();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "edge_net_config_reset failed: %s", esp_err_to_name(err));
        return;
    }

    memset(&s_active_cfg, 0, sizeof(s_active_cfg));
    s_active_cfg.has_wifi = true;
    s_active_cfg.has_mqtt = true;
    strncpy(s_active_cfg.ssid, CONFIG_GATEWAY_WIFI_SSID, sizeof(s_active_cfg.ssid) - 1U);
    strncpy(s_active_cfg.pass, CONFIG_GATEWAY_WIFI_PASSWORD, sizeof(s_active_cfg.pass) - 1U);
    strncpy(s_active_cfg.mqtt_uri, CONFIG_GATEWAY_MQTT_URI, sizeof(s_active_cfg.mqtt_uri) - 1U);
    strncpy(s_active_cfg.mqtt_client_id, CONFIG_GATEWAY_MQTT_CLIENT_ID,
            sizeof(s_active_cfg.mqtt_client_id) - 1U);
    strncpy(s_active_cfg.mqtt_username, CONFIG_GATEWAY_MQTT_USERNAME,
            sizeof(s_active_cfg.mqtt_username) - 1U);
    strncpy(s_active_cfg.mqtt_password, CONFIG_GATEWAY_MQTT_PASSWORD,
            sizeof(s_active_cfg.mqtt_password) - 1U);

    uint32_t tx_id = (uint32_t)atomic_fetch_add(&s_reset_tx_seq, 1U);
    ESP_LOGW(TAG, "net_reset: erased gw_net, reconfiguring to defaults (tx_id=%lu)",
             (unsigned long)tx_id);
    (void)net_mqtt_reconfigure_ex(s_active_cfg.ssid,
                                  s_active_cfg.pass,
                                  s_active_cfg.mqtt_uri,
                                  s_active_cfg.mqtt_client_id,
                                  s_active_cfg.mqtt_username,
                                  s_active_cfg.mqtt_password,
                                  tx_id);
}

static void prov_worker_task(void *arg)
{
    (void)arg;
    ESP_ERROR_CHECK(esp_task_wdt_add(NULL));
    ESP_LOGI(TAG, "prov_worker started on Core %d", xPortGetCoreID());

    prov_event_t ev;
    while (1) {
        esp_task_wdt_reset();
        if (xQueueReceive(s_prov_queue, &ev, pdMS_TO_TICKS(500)) == pdTRUE) {
            esp_task_wdt_reset();
            switch (ev.type) {
                case PROV_EV_SUBMIT:
                    handle_prov_submit(&ev);
                    memset(&ev.req, 0, sizeof(ev.req));
                    break;
                case PROV_EV_OPEN_PHYSICAL_WINDOW:
                    ESP_LOGI(TAG, "Opening/upgrading BLE PHYSICAL window from UI 3s hold");
                    (void)ble_gateway_open_window(BLE_WINDOW_PHYSICAL, 0U);
                    break;
                case PROV_EV_NET_RESET:
                    handle_net_reset();
                    break;
                default:
                    break;
            }
        }
    }
}

esp_err_t prov_worker_init(const prov_net_snapshot_t *initial_snapshot)
{
    prov_txn_init(&s_txn);
    sync_atomic_state();

    memset(&s_active_cfg, 0, sizeof(s_active_cfg));
    if (initial_snapshot) {
        s_active_cfg = *initial_snapshot;
    }

    if (!s_prov_queue) {
        s_prov_queue = xQueueCreate(PROV_WORKER_QUEUE_DEPTH, sizeof(prov_event_t));
        if (!s_prov_queue) {
            return ESP_ERR_NO_MEM;
        }
    }
    return ESP_OK;
}

esp_err_t prov_worker_start(void)
{
    if (!ble_gateway_is_enabled()) {
        return ESP_OK;
    }
    if (!s_prov_queue) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_prov_task) {
        return ESP_OK;
    }
    if (xTaskCreatePinnedToCore(prov_worker_task, "prov_worker", PROV_WORKER_STACK_BYTES,
                                NULL, PROV_WORKER_PRIORITY, &s_prov_task, 0) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t prov_worker_submit_from_ble(const ble_prov_req_t *req,
                                      uint16_t conn_handle,
                                      uint32_t conn_gen,
                                      ble_window_type_t window_type,
                                      void *ctx)
{
    (void)ctx;
    if (!req) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_prov_queue || !s_prov_task) {
        return ESP_ERR_INVALID_STATE;
    }

    prov_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.type        = PROV_EV_SUBMIT;
    ev.req         = *req;
    ev.conn_handle = conn_handle;
    ev.conn_gen    = conn_gen;
    ev.window_type = window_type;

    BaseType_t ok = xQueueSend(s_prov_queue, &ev, 0);
    memset(&ev.req, 0, sizeof(ev.req));
    return (ok == pdTRUE) ? ESP_OK : ESP_ERR_NO_MEM;
}

void prov_worker_request_physical_window(void)
{
    if (!s_prov_queue || !s_prov_task) {
        return;
    }
    prov_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = PROV_EV_OPEN_PHYSICAL_WINDOW;
    if (xQueueSend(s_prov_queue, &ev, 0) != pdTRUE) {
        ESP_LOGW(TAG, "prov_worker queue full, physical window request dropped");
    }
}

esp_err_t prov_worker_request_net_reset(void)
{
    if (!s_prov_queue || !s_prov_task) {
        return ESP_ERR_INVALID_STATE;
    }
    prov_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = PROV_EV_NET_RESET;
    return (xQueueSend(s_prov_queue, &ev, 0) == pdTRUE) ? ESP_OK : ESP_ERR_NO_MEM;
}

bool prov_worker_is_active(void)
{
    return (prov_txn_state_t)atomic_load(&s_atomic_state) != PROV_STATE_IDLE;
}

const char *prov_worker_get_state_str(void)
{
    return prov_txn_state_to_str((prov_txn_state_t)atomic_load(&s_atomic_state));
}

uint32_t prov_worker_get_stack_hwm_bytes(void)
{
    if (!s_prov_task) {
        return 0U;
    }
    return (uint32_t)(uxTaskGetStackHighWaterMark(s_prov_task) * sizeof(StackType_t));
}
