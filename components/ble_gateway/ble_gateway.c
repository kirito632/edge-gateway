#include "sdkconfig.h"
#include "ble_gateway.h"

const char *ble_gateway_window_to_str(ble_window_type_t window_type)
{
    switch (window_type) {
        case BLE_WINDOW_REMOTE:   return "remote";
        case BLE_WINDOW_PHYSICAL: return "physical";
        case BLE_WINDOW_NONE:
        default:                  return "none";
    }
}

#if !CONFIG_GATEWAY_BLE_ENABLE

esp_err_t ble_gateway_init(const ble_gateway_config_t *cfg)
{
    (void)cfg;
    return ESP_OK;
}

esp_err_t ble_gateway_open_window(ble_window_type_t type, uint32_t timeout_s)
{
    (void)type;
    (void)timeout_s;
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t ble_gateway_close_window(void)
{
    return ESP_OK;
}

esp_err_t ble_gateway_unpair_all(void)
{
    return ESP_ERR_NOT_SUPPORTED;
}

bool ble_gateway_is_enabled(void)
{
    return false;
}

bool ble_gateway_is_connected(void)
{
    return false;
}

bool ble_gateway_is_advertising(void)
{
    return false;
}

ble_window_type_t ble_gateway_get_window(void)
{
    return BLE_WINDOW_NONE;
}

uint16_t ble_gateway_get_att_mtu(uint16_t conn_handle)
{
    (void)conn_handle;
    return 23U;
}

esp_err_t ble_gateway_update_status(const ble_status_snapshot_t *snap, bool critical)
{
    (void)snap;
    (void)critical;
    return ESP_OK;
}

esp_err_t ble_gateway_send_prov_status(uint16_t conn_handle,
                                       uint32_t conn_gen,
                                       const char *json,
                                       size_t len)
{
    (void)conn_handle;
    (void)conn_gen;
    (void)json;
    (void)len;
    return ESP_OK;
}

esp_err_t ble_gateway_send_ops_ack(uint16_t conn_handle,
                                   uint32_t conn_gen,
                                   const char *ack_json,
                                   size_t ack_len,
                                   const char *result_json,
                                   size_t result_len)
{
    (void)conn_handle;
    (void)conn_gen;
    (void)ack_json;
    (void)ack_len;
    (void)result_json;
    (void)result_len;
    return ESP_OK;
}

esp_err_t ble_gateway_wait_notify_tx(uint32_t timeout_ms)
{
    (void)timeout_ms;
    return ESP_OK;
}

UBaseType_t ble_gateway_get_tx_task_hwm(void)
{
    return 0;
}

#else /* CONFIG_GATEWAY_BLE_ENABLE */

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "host/ble_att.h"
#include "host/ble_gap.h"
#include "host/ble_gatt.h"
#include "host/ble_hs.h"
#include "host/ble_sm.h"
#include "host/ble_store.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "services/gap/ble_svc_gap.h"
#include "store/config/ble_store_config.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

static const char *TAG = "ble_gateway";

#define BLE_GW_CTRL_TX_QUEUE_DEPTH 8U
#define BLE_GW_TX_TASK_STACK_SIZE  4096U
#define BLE_GW_TX_TASK_PRIO        3U
#define BLE_GW_TX_POLL_MS          200U

extern uint16_t g_ble_gw_prov_status_val_handle;
extern uint16_t g_ble_gw_dev_status_val_handle;
extern uint16_t g_ble_gw_ops_ack_val_handle;
extern int ble_gw_gatt_svr_init(void);
extern void ble_store_config_init(void);

typedef enum {
    BLE_CTRL_TX_PROV_STATUS = 1,
    BLE_CTRL_TX_OPS_ACK     = 2,
} ble_ctrl_tx_kind_t;

typedef struct {
    ble_ctrl_tx_kind_t kind;
    uint16_t           conn_handle;
    uint32_t           conn_gen;
    uint32_t           ack_seq;
    uint16_t           len;
    char               data[BLE_NOTIFY_MAX_PAYLOAD];
} ble_ctrl_tx_item_t;

static SemaphoreHandle_t s_ble_mutex        = NULL;
static SemaphoreHandle_t s_notify_tx_sem    = NULL;
static QueueHandle_t     s_ctrl_tx_queue    = NULL;
static TaskHandle_t      s_ble_tx_task      = NULL;

static ble_gateway_config_t s_cfg;
static ble_notify_sched_t   s_status_sched;

static bool              s_enabled          = false;
static bool              s_hs_synced        = false;
static bool              s_advertising      = false;
static bool              s_connected        = false;
static uint8_t           s_own_addr_type    = BLE_OWN_ADDR_PUBLIC;
static uint16_t          s_conn_handle      = BLE_HS_CONN_HANDLE_NONE;
static uint32_t          s_conn_gen         = 0U;
static bool              s_cccd_prov_status = false;
static bool              s_cccd_dev_status  = false;
static bool              s_cccd_ops_ack     = false;
static ble_window_type_t s_window_type      = BLE_WINDOW_NONE;
static int64_t           s_window_deadline_us = 0;
static bool              s_passkey_shown    = false;

static ble_status_snapshot_t s_last_snap;
static bool                  s_has_snap = false;

static char     s_prov_status_cache[BLE_GW_PROV_STATUS_MAX_LEN + 1U] = "{\"state\":\"IDLE\"}";
static size_t   s_prov_status_len = 16U;

static char     s_ops_result_cache[BLE_GW_OPS_RESULT_MAX_LEN + 1U];
static size_t   s_ops_result_len      = 0U;
static uint32_t s_ops_result_conn_gen = 0U;

static atomic_uint_fast32_t s_ops_ack_seq               = ATOMIC_VAR_INIT(0U);
static atomic_uint_fast32_t s_latest_ops_ack_target_seq = ATOMIC_VAR_INIT(0U);
static atomic_uint_fast32_t s_inflight_ops_ack_seq      = ATOMIC_VAR_INIT(0U);
static atomic_uint_fast32_t s_completed_ops_ack_seq     = ATOMIC_VAR_INIT(0U);

static void complete_ops_ack_seq(uint32_t seq)
{
    uint32_t cur = (uint32_t)atomic_load_explicit(&s_completed_ops_ack_seq, memory_order_acquire);
    while ((int32_t)(seq - cur) > 0) {
        uint_fast32_t expected = cur;
        if (atomic_compare_exchange_weak_explicit(&s_completed_ops_ack_seq,
                                                  &expected,
                                                  seq,
                                                  memory_order_release,
                                                  memory_order_acquire)) {
            break;
        }
        cur = (uint32_t)expected;
    }
    if (s_notify_tx_sem) {
        xSemaphoreGive(s_notify_tx_sem);
    }
}

static void complete_all_pending_ops_acks(void)
{
    uint32_t target = (uint32_t)atomic_load_explicit(&s_latest_ops_ack_target_seq,
                                                     memory_order_acquire);
    complete_ops_ack_seq(target);
}

static int ble_gap_event_cb(struct ble_gap_event *event, void *arg);
static void ble_start_advertising_locked(void);
static void ble_stop_advertising_locked(void);

static void notify_passkey_display(bool show, uint32_t passkey)
{
    ble_passkey_display_cb_t cb = NULL;
    void *ctx = NULL;
    bool should_call = false;

    if (s_ble_mutex && xSemaphoreTake(s_ble_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        cb = s_cfg.passkey_display_cb;
        ctx = s_cfg.cb_ctx;
        if (show) {
            s_passkey_shown = true;
            should_call = (cb != NULL);
        } else if (s_passkey_shown) {
            s_passkey_shown = false;
            should_call = (cb != NULL);
        }
        xSemaphoreGive(s_ble_mutex);
    }

    if (should_call && cb) {
        cb(show, passkey, ctx);
    }
}

static bool is_conn_authenticated(uint16_t conn_handle)
{
    struct ble_gap_conn_desc desc;
    if (ble_gap_conn_find(conn_handle, &desc) != 0) {
        return false;
    }
    return (desc.sec_state.encrypted && desc.sec_state.authenticated);
}

static void ble_stop_advertising_locked(void)
{
    if (s_advertising) {
        int rc = ble_gap_adv_stop();
        if (rc != 0 && rc != BLE_HS_EALREADY) {
            ESP_LOGW(TAG, "ble_gap_adv_stop rc=%d", rc);
        }
        s_advertising = false;
    }
}

static void ble_start_advertising_locked(void)
{
    if (!s_hs_synced || s_connected || s_window_type == BLE_WINDOW_NONE) {
        return;
    }
    if (s_advertising) {
        return;
    }

    struct ble_hs_adv_fields fields;
    memset(&fields, 0, sizeof(fields));
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;

    const char *name = ble_svc_gap_device_name();
    fields.name = (uint8_t *)name;
    fields.name_len = (uint8_t)strlen(name);
    fields.name_is_complete = 1;

    int rc = ble_gap_adv_set_fields(&fields);
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_gap_adv_set_fields failed: rc=%d", rc);
        return;
    }

    struct ble_gap_adv_params adv_params;
    memset(&adv_params, 0, sizeof(adv_params));
    adv_params.conn_mode = BLE_GAP_CONN_MODE_UND;
    adv_params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    adv_params.itvl_min  = 0x00A0; /* 100 ms */
    adv_params.itvl_max  = 0x00F0; /* 150 ms */

    rc = ble_gap_adv_start(s_own_addr_type, NULL, BLE_HS_FOREVER,
                           &adv_params, ble_gap_event_cb, NULL);
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        ESP_LOGE(TAG, "ble_gap_adv_start failed: rc=%d", rc);
        return;
    }

    s_advertising = true;
    ESP_LOGI(TAG, "BLE advertising started (window=%s)", ble_gateway_window_to_str(s_window_type));
}

static void ble_on_reset(int reason)
{
    ESP_LOGW(TAG, "NimBLE host reset: reason=%d", reason);
    if (s_ble_mutex && xSemaphoreTake(s_ble_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        s_hs_synced = false;
        s_advertising = false;
        s_connected = false;
        s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
        s_cccd_prov_status = false;
        s_cccd_dev_status = false;
        s_cccd_ops_ack = false;
        xSemaphoreGive(s_ble_mutex);
    }
    notify_passkey_display(false, 0U);
    complete_all_pending_ops_acks();
}

static void ble_on_sync(void)
{
    int rc = ble_hs_util_ensure_addr(0);
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_hs_util_ensure_addr failed: rc=%d", rc);
        return;
    }

    rc = ble_hs_id_infer_auto(0, &s_own_addr_type);
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_hs_id_infer_auto failed: rc=%d", rc);
        return;
    }

    if (s_ble_mutex && xSemaphoreTake(s_ble_mutex, pdMS_TO_TICKS(200)) == pdTRUE) {
        s_hs_synced = true;
        if (s_window_type != BLE_WINDOW_NONE) {
            ble_start_advertising_locked();
        }
        xSemaphoreGive(s_ble_mutex);
    }
    ESP_LOGI(TAG, "NimBLE host synced (addr_type=%u)", (unsigned)s_own_addr_type);
}

static int ble_gap_event_cb(struct ble_gap_event *event, void *arg)
{
    (void)arg;

    switch (event->type) {
        case BLE_GAP_EVENT_CONNECT: {
            if (event->connect.status == 0) {
                uint16_t handle = event->connect.conn_handle;
                uint32_t gen = 0U;
                if (xSemaphoreTake(s_ble_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
                    s_advertising      = false;
                    s_connected        = true;
                    s_conn_handle      = handle;
                    s_conn_gen++;
                    gen                = s_conn_gen;
                    s_cccd_prov_status = false;
                    s_cccd_dev_status  = false;
                    s_cccd_ops_ack     = false;
                    xSemaphoreGive(s_ble_mutex);
                }
                ESP_LOGI(TAG, "BLE connected: handle=%u gen=%lu",
                         (unsigned)handle, (unsigned long)gen);
                /* Proactively request 247B ATT MTU */
                (void)ble_gattc_exchange_mtu(handle, NULL, NULL);
            } else {
                ESP_LOGW(TAG, "BLE connect failed: status=%d", event->connect.status);
                if (xSemaphoreTake(s_ble_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
                    s_advertising = false;
                    if (s_window_type != BLE_WINDOW_NONE) {
                        ble_start_advertising_locked();
                    }
                    xSemaphoreGive(s_ble_mutex);
                }
            }
            return 0;
        }

        case BLE_GAP_EVENT_DISCONNECT: {
            ESP_LOGI(TAG, "BLE disconnected: reason=%d", event->disconnect.reason);
            notify_passkey_display(false, 0U);
            if (xSemaphoreTake(s_ble_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
                s_connected        = false;
                s_conn_handle      = BLE_HS_CONN_HANDLE_NONE;
                s_cccd_prov_status = false;
                s_cccd_dev_status  = false;
                s_cccd_ops_ack     = false;
                if (s_window_type != BLE_WINDOW_NONE) {
                    ble_start_advertising_locked();
                }
                xSemaphoreGive(s_ble_mutex);
            }
            complete_all_pending_ops_acks();
            return 0;
        }

        case BLE_GAP_EVENT_PASSKEY_ACTION: {
            if (event->passkey.params.action == BLE_SM_IOACT_DISP) {
                ble_window_type_t win = BLE_WINDOW_NONE;
                if (xSemaphoreTake(s_ble_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
                    win = s_window_type;
                    xSemaphoreGive(s_ble_mutex);
                }

                if (win != BLE_WINDOW_PHYSICAL) {
                    ESP_LOGW(TAG, "New pairing rejected outside PHYSICAL window (window=%s)",
                             ble_gateway_window_to_str(win));
                    (void)ble_gap_terminate(event->passkey.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
                    return 0;
                }

                struct ble_sm_io pkey;
                memset(&pkey, 0, sizeof(pkey));
                pkey.action  = BLE_SM_IOACT_DISP;
                pkey.passkey = esp_random() % 1000000U;
                int rc = ble_sm_inject_io(event->passkey.conn_handle, &pkey);
                if (rc == 0) {
                    ESP_LOGI(TAG, "Generated one-time LE SC Passkey (displayed on LCD)");
                    notify_passkey_display(true, pkey.passkey);
                } else {
                    ESP_LOGE(TAG, "ble_sm_inject_io failed: rc=%d", rc);
                }
            } else {
                /* DISPLAY_ONLY SC-Only: reject any unexpected IO action (e.g. Just Works) */
                ESP_LOGW(TAG, "Unsupported passkey action=%u rejected",
                         (unsigned)event->passkey.params.action);
                (void)ble_gap_terminate(event->passkey.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
            }
            return 0;
        }

        case BLE_GAP_EVENT_ENC_CHANGE: {
            notify_passkey_display(false, 0U);
            if (event->enc_change.status != 0) {
                ESP_LOGW(TAG, "BLE encryption failed: status=%d", event->enc_change.status);
                (void)ble_gap_terminate(event->enc_change.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
                return 0;
            }
            struct ble_gap_conn_desc desc;
            if (ble_gap_conn_find(event->enc_change.conn_handle, &desc) == 0) {
                if (!desc.sec_state.encrypted || !desc.sec_state.authenticated) {
                    ESP_LOGW(TAG, "Unauthenticated/Legacy link rejected (enc=%u auth=%u)",
                             (unsigned)desc.sec_state.encrypted,
                             (unsigned)desc.sec_state.authenticated);
                    (void)ble_gap_terminate(event->enc_change.conn_handle,
                                            BLE_ERR_REM_USER_CONN_TERM);
                } else {
                    ESP_LOGI(TAG, "BLE link encrypted & authenticated (bonded=%u)",
                             (unsigned)desc.sec_state.bonded);
                }
            }
            return 0;
        }

        case BLE_GAP_EVENT_REPEAT_PAIRING: {
            ble_window_type_t win = BLE_WINDOW_NONE;
            if (xSemaphoreTake(s_ble_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
                win = s_window_type;
                xSemaphoreGive(s_ble_mutex);
            }
            if (win != BLE_WINDOW_PHYSICAL) {
                ESP_LOGW(TAG, "Repeat pairing rejected outside PHYSICAL window");
                return BLE_GAP_REPEAT_PAIRING_IGNORE;
            }
            struct ble_gap_conn_desc desc;
            if (ble_gap_conn_find(event->repeat_pairing.conn_handle, &desc) == 0) {
                ble_store_util_delete_peer(&desc.peer_id_addr);
            }
            return BLE_GAP_REPEAT_PAIRING_RETRY;
        }

        case BLE_GAP_EVENT_SUBSCRIBE: {
            if (xSemaphoreTake(s_ble_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
                if (event->subscribe.conn_handle == s_conn_handle) {
                    if (event->subscribe.attr_handle == g_ble_gw_prov_status_val_handle) {
                        s_cccd_prov_status = (event->subscribe.cur_notify != 0);
                    } else if (event->subscribe.attr_handle == g_ble_gw_dev_status_val_handle) {
                        s_cccd_dev_status = (event->subscribe.cur_notify != 0);
                    } else if (event->subscribe.attr_handle == g_ble_gw_ops_ack_val_handle) {
                        s_cccd_ops_ack = (event->subscribe.cur_notify != 0);
                    }
                }
                xSemaphoreGive(s_ble_mutex);
            }
            return 0;
        }

        case BLE_GAP_EVENT_MTU: {
            ESP_LOGI(TAG, "ATT MTU updated: handle=%u mtu=%u",
                     (unsigned)event->mtu.conn_handle,
                     (unsigned)event->mtu.value);
            return 0;
        }

        case BLE_GAP_EVENT_NOTIFY_TX: {
            if (event->notify_tx.attr_handle == g_ble_gw_ops_ack_val_handle) {
                uint32_t inflight = (uint32_t)atomic_load_explicit(&s_inflight_ops_ack_seq,
                                                                   memory_order_acquire);
                if (inflight != 0U) {
                    complete_ops_ack_seq(inflight);
                }
            }
            return 0;
        }

        case BLE_GAP_EVENT_ADV_COMPLETE: {
            if (xSemaphoreTake(s_ble_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
                s_advertising = false;
                xSemaphoreGive(s_ble_mutex);
            }
            return 0;
        }

        default:
            return 0;
    }
}

static void ble_host_task(void *param)
{
    (void)param;
    ESP_LOGI(TAG, "NimBLE host task started on Core %d", xPortGetCoreID());
    nimble_port_run();
    nimble_port_freertos_deinit();
}

static void send_notify_mtu_safe(uint16_t conn_handle,
                                 uint16_t attr_handle,
                                 const char *payload,
                                 size_t len,
                                 bool is_ops_ack,
                                 uint32_t ack_seq)
{
    uint16_t mtu = ble_att_mtu(conn_handle);
    uint16_t eff = ble_prov_eff_mtu(mtu);
    if (eff == 0U) {
        if (is_ops_ack) {
            complete_ops_ack_seq(ack_seq);
        }
        return;
    }

    char fallback[32];
    const char *tx_ptr = payload;
    size_t tx_len = len;

    if (tx_len > eff) {
        /* Never silently truncate JSON; emit a valid compact JSON summary fitting eff_mtu */
        if (is_ops_ack) {
            bool ok_flag = (strstr(payload, "\"ok\":true") != NULL);
            bool more_flag = (strstr(payload, "\"more\":true") != NULL);
            int n = snprintf(fallback, sizeof(fallback),
                             "{\"ok\":%d,\"m\":%d}", ok_flag ? 1 : 0, more_flag ? 1 : 0);
            if (n <= 0 || (size_t)n > eff) {
                complete_ops_ack_seq(ack_seq);
                return;
            }
            tx_ptr = fallback;
            tx_len = (size_t)n;
        } else {
            int n = snprintf(fallback, sizeof(fallback), "{\"err\":\"MTU\"}");
            if (n <= 0 || (size_t)n > eff) {
                return;
            }
            tx_ptr = fallback;
            tx_len = (size_t)n;
        }
        ESP_LOGW(TAG, "Notify downgraded for low MTU=%u (orig=%u -> %u)",
                 (unsigned)mtu, (unsigned)len, (unsigned)tx_len);
    }

    struct os_mbuf *om = ble_hs_mbuf_from_flat(tx_ptr, (uint16_t)tx_len);
    if (!om) {
        ESP_LOGW(TAG, "ble_hs_mbuf_from_flat OOM");
        if (is_ops_ack) {
            complete_ops_ack_seq(ack_seq);
        }
        return;
    }

    if (is_ops_ack) {
        atomic_store_explicit(&s_inflight_ops_ack_seq, ack_seq, memory_order_release);
    }
    int rc = ble_gatts_notify_custom(conn_handle, attr_handle, om);
    if (rc != 0) {
        ESP_LOGW(TAG, "ble_gatts_notify_custom failed: rc=%d", rc);
        if (is_ops_ack) {
            complete_ops_ack_seq(ack_seq);
        }
    }
}

static void ble_tx_task(void *arg)
{
    (void)arg;
    esp_err_t wdt_err = esp_task_wdt_add(NULL);
    if (wdt_err != ESP_OK) {
        ESP_LOGW(TAG, "esp_task_wdt_add(ble_tx) failed: %s", esp_err_to_name(wdt_err));
    }

    ble_ctrl_tx_item_t item;
    char dev_buf[BLE_NOTIFY_MAX_PAYLOAD + 1U];

    while (1) {
        /* 1. Feed TWDT every <= 500ms slice (BLE_GW_TX_POLL_MS = 200ms) */
        esp_task_wdt_reset();

        /* 2. Enforce maintenance window timeout */
        bool should_close_window = false;
        if (xSemaphoreTake(s_ble_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
            if (s_window_type != BLE_WINDOW_NONE && s_window_deadline_us > 0 &&
                esp_timer_get_time() >= s_window_deadline_us) {
                should_close_window = true;
            }
            xSemaphoreGive(s_ble_mutex);
        }
        if (should_close_window) {
            ESP_LOGI(TAG, "BLE maintenance window expired");
            (void)ble_gateway_close_window();
        }

        /* 3. Drain high-priority control notifications (Prov Status / Ops Ack) */
        if (xQueueReceive(s_ctrl_tx_queue, &item, pdMS_TO_TICKS(BLE_GW_TX_POLL_MS)) == pdTRUE) {
            bool can_send = false;
            uint16_t attr_handle = 0U;

            if (xSemaphoreTake(s_ble_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
                if (s_connected && s_conn_handle == item.conn_handle &&
                    s_conn_gen == item.conn_gen) {
                    if (item.kind == BLE_CTRL_TX_PROV_STATUS && s_cccd_prov_status) {
                        can_send = true;
                        attr_handle = g_ble_gw_prov_status_val_handle;
                    } else if (item.kind == BLE_CTRL_TX_OPS_ACK && s_cccd_ops_ack) {
                        can_send = true;
                        attr_handle = g_ble_gw_ops_ack_val_handle;
                    }
                }
                xSemaphoreGive(s_ble_mutex);
            }

            if (can_send && is_conn_authenticated(item.conn_handle)) {
                send_notify_mtu_safe(item.conn_handle, attr_handle,
                                     item.data, item.len,
                                     item.kind == BLE_CTRL_TX_OPS_ACK,
                                     item.ack_seq);
            } else if (item.kind == BLE_CTRL_TX_OPS_ACK) {
                /* Stale connection or unsubscribed: advance completion seq so waiter never hangs */
                complete_ops_ack_seq(item.ack_seq);
            }
        }

        /* 4. Pop rate-limited / critical Device Status Notify */
        bool has_dev_notify = false;
        size_t dev_len = 0U;
        uint16_t cur_handle = BLE_HS_CONN_HANDLE_NONE;
        ble_status_snapshot_t snap_copy;
        bool has_snap_copy = false;

        if (xSemaphoreTake(s_ble_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
            if (s_connected && s_cccd_dev_status) {
                uint64_t now_ms = (uint64_t)(esp_timer_get_time() / 1000LL);
                bool is_crit = false;
                if (ble_notify_sched_pop(&s_status_sched, now_ms,
                                         dev_buf, sizeof(dev_buf) - 1U,
                                         &dev_len, &is_crit)) {
                    dev_buf[dev_len] = '\0';
                    cur_handle = s_conn_handle;
                    has_dev_notify = true;
                    if (s_has_snap) {
                        snap_copy = s_last_snap;
                        has_snap_copy = true;
                    }
                }
            }
            xSemaphoreGive(s_ble_mutex);
        }

        if (has_dev_notify && is_conn_authenticated(cur_handle)) {
            uint16_t mtu = ble_att_mtu(cur_handle);
            uint16_t eff = ble_prov_eff_mtu(mtu);
            if (dev_len > eff && has_snap_copy) {
                bool degraded = false;
                if (ble_prov_format_status_notify(&snap_copy, mtu,
                                                  dev_buf, sizeof(dev_buf),
                                                  &dev_len, &degraded)) {
                    send_notify_mtu_safe(cur_handle, g_ble_gw_dev_status_val_handle,
                                         dev_buf, dev_len, false, 0U);
                }
            } else {
                send_notify_mtu_safe(cur_handle, g_ble_gw_dev_status_val_handle,
                                     dev_buf, dev_len, false, 0U);
            }
        }
    }
}

/* ==================== GATT Server Bridge Hooks ==================== */

int ble_gw_on_prov_write(uint16_t conn_handle, const char *data, size_t len)
{
    if (!is_conn_authenticated(conn_handle)) {
        return BLE_ATT_ERR_INSUFFICIENT_AUTHEN;
    }

    ble_prov_submit_cb_t cb = NULL;
    void *ctx = NULL;
    bool tls_only = false;
    uint32_t conn_gen = 0U;
    ble_window_type_t win = BLE_WINDOW_NONE;

    if (xSemaphoreTake(s_ble_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        return BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    if (!s_connected || s_conn_handle != conn_handle) {
        xSemaphoreGive(s_ble_mutex);
        return BLE_ATT_ERR_UNLIKELY;
    }
    cb       = s_cfg.prov_submit_cb;
    ctx      = s_cfg.cb_ctx;
    tls_only = s_cfg.tls_only_uri;
    conn_gen = s_conn_gen;
    win      = s_window_type;
    xSemaphoreGive(s_ble_mutex);

    ble_prov_req_t req;
    ble_prov_parse_err_t perr = ble_prov_parse_json(data, len, tls_only, &req);
    if (perr != BLE_PROV_PARSE_OK) {
        char err_json[96];
        int n = snprintf(err_json, sizeof(err_json),
                         "{\"state\":\"IDLE\",\"result\":\"FAILED\",\"err\":\"%s\"}",
                         ble_prov_parse_err_to_str(perr));
        if (n > 0 && (size_t)n < sizeof(err_json)) {
            (void)ble_gateway_send_prov_status(conn_handle, conn_gen, err_json, (size_t)n);
        }
        memset(&req, 0, sizeof(req));
        return 0;
    }

    if (!cb) {
        memset(&req, 0, sizeof(req));
        return BLE_ATT_ERR_UNLIKELY;
    }

    esp_err_t err = cb(&req, conn_handle, conn_gen, win, ctx);
    memset(&req, 0, sizeof(req));

    if (err == ESP_ERR_NO_MEM) {
        return BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    return (err == ESP_OK) ? 0 : BLE_ATT_ERR_UNLIKELY;
}

int ble_gw_on_ops_write(uint16_t conn_handle, const char *data, size_t len)
{
    if (!is_conn_authenticated(conn_handle)) {
        return BLE_ATT_ERR_INSUFFICIENT_AUTHEN;
    }

    ble_ops_cmd_cb_t cb = NULL;
    void *ctx = NULL;
    uint32_t conn_gen = 0U;
    ble_window_type_t win = BLE_WINDOW_NONE;

    if (xSemaphoreTake(s_ble_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        return BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    if (!s_connected || s_conn_handle != conn_handle) {
        xSemaphoreGive(s_ble_mutex);
        return BLE_ATT_ERR_UNLIKELY;
    }
    cb       = s_cfg.ops_cmd_cb;
    ctx      = s_cfg.cb_ctx;
    conn_gen = s_conn_gen;
    win      = s_window_type;
    xSemaphoreGive(s_ble_mutex);

    if (!cb) {
        return BLE_ATT_ERR_UNLIKELY;
    }

    esp_err_t err = cb(data, len, conn_handle, conn_gen, win, ctx);
    if (err == ESP_ERR_NO_MEM) {
        return BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    return (err == ESP_OK) ? 0 : BLE_ATT_ERR_UNLIKELY;
}

int ble_gw_read_prov_status(char *out_buf, size_t out_cap, size_t *out_len)
{
    if (!out_buf || !out_len || out_cap == 0U) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    if (xSemaphoreTake(s_ble_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        return BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    size_t copy_len = s_prov_status_len;
    if (copy_len >= out_cap) {
        copy_len = out_cap - 1U;
    }
    memcpy(out_buf, s_prov_status_cache, copy_len);
    out_buf[copy_len] = '\0';
    *out_len = copy_len;
    xSemaphoreGive(s_ble_mutex);
    return 0;
}

int ble_gw_read_device_status(char *out_buf, size_t out_cap, size_t *out_len)
{
    if (!out_buf || !out_len || out_cap == 0U) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    ble_status_snapshot_t snap;
    bool has_snap = false;

    if (xSemaphoreTake(s_ble_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        return BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    has_snap = s_has_snap;
    if (has_snap) {
        snap = s_last_snap;
    }
    xSemaphoreGive(s_ble_mutex);

    if (!has_snap) {
        int n = snprintf(out_buf, out_cap, "{\"ready\":false}");
        *out_len = (n > 0 && (size_t)n < out_cap) ? (size_t)n : 0U;
        return 0;
    }

    bool degraded = false;
    /* Full JSON for GATT Long Read (pass preferred MTU so full snapshot is formatted) */
    if (!ble_prov_format_status_notify(&snap, BLE_GW_PREFERRED_MTU,
                                       out_buf, out_cap, out_len, &degraded)) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    return 0;
}

int ble_gw_read_ops_result(uint16_t conn_handle, char *out_buf, size_t out_cap, size_t *out_len)
{
    if (!out_buf || !out_len || out_cap == 0U) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    if (xSemaphoreTake(s_ble_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        return BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    if (!s_connected || s_conn_handle != conn_handle ||
        s_ops_result_conn_gen != s_conn_gen || s_ops_result_len == 0U) {
        *out_len = 0U;
        xSemaphoreGive(s_ble_mutex);
        return 0;
    }
    size_t copy_len = s_ops_result_len;
    if (copy_len >= out_cap) {
        copy_len = out_cap - 1U;
    }
    memcpy(out_buf, s_ops_result_cache, copy_len);
    out_buf[copy_len] = '\0';
    *out_len = copy_len;
    xSemaphoreGive(s_ble_mutex);
    return 0;
}

/* ==================== Public API ==================== */

esp_err_t ble_gateway_init(const ble_gateway_config_t *cfg)
{
    if (s_enabled) {
        return ESP_OK;
    }

    /* Startup internal memory gate: skip BLE gracefully instead of aborting */
    size_t largest_internal = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    size_t min_required = (size_t)CONFIG_GATEWAY_BLE_MIN_INTERNAL_BLOCK_KB * 1024U;
    if (largest_internal < min_required) {
        ESP_LOGW(TAG, "Skipping BLE init: internal largest block %uB < %uB threshold",
                 (unsigned)largest_internal, (unsigned)min_required);
        return ESP_ERR_NO_MEM;
    }

    s_ble_mutex = xSemaphoreCreateMutex();
    s_notify_tx_sem = xSemaphoreCreateBinary();
    s_ctrl_tx_queue = xQueueCreate(BLE_GW_CTRL_TX_QUEUE_DEPTH, sizeof(ble_ctrl_tx_item_t));
    if (!s_ble_mutex || !s_notify_tx_sem || !s_ctrl_tx_queue) {
        ESP_LOGE(TAG, "Failed to allocate BLE synchronization primitives");
        return ESP_ERR_NO_MEM;
    }

    memset(&s_cfg, 0, sizeof(s_cfg));
    if (cfg) {
        s_cfg = *cfg;
    }
    uint32_t notify_min_ms = (s_cfg.notify_min_ms > 0U)
                                 ? s_cfg.notify_min_ms
                                 : (uint32_t)CONFIG_GATEWAY_BLE_NOTIFY_MIN_MS;
    ble_notify_sched_init(&s_status_sched, notify_min_ms);

    esp_err_t err = nimble_port_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nimble_port_init failed: %s", esp_err_to_name(err));
        return err;
    }

    /* LE Secure Connections Only + DISPLAY_ONLY + MITM + Bonding */
    ble_hs_cfg.reset_cb          = ble_on_reset;
    ble_hs_cfg.sync_cb           = ble_on_sync;
    ble_hs_cfg.store_status_cb   = ble_store_util_status_rr;
    ble_hs_cfg.sm_io_cap         = BLE_SM_IO_CAP_DISP_ONLY;
    ble_hs_cfg.sm_bonding        = 1;
    ble_hs_cfg.sm_mitm           = 1;
    ble_hs_cfg.sm_sc             = 1;
    ble_hs_cfg.sm_our_key_dist   = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;

    ble_store_config_init();
    (void)ble_att_set_preferred_mtu(BLE_GW_PREFERRED_MTU);

    if (ble_gw_gatt_svr_init() != 0) {
        return ESP_FAIL;
    }

    (void)ble_svc_gap_device_name_set(CONFIG_GATEWAY_BLE_DEVICE_NAME);

    nimble_port_freertos_init(ble_host_task);

    BaseType_t ok = xTaskCreatePinnedToCore(ble_tx_task, "ble_tx",
                                            BLE_GW_TX_TASK_STACK_SIZE, NULL,
                                            BLE_GW_TX_TASK_PRIO, &s_ble_tx_task, 0);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "Failed to create ble_tx task");
        return ESP_ERR_NO_MEM;
    }

    s_enabled = true;
    ESP_LOGI(TAG, "BLE gateway initialized (name=%s, min_block=%uKB, internal_largest=%uB)",
             CONFIG_GATEWAY_BLE_DEVICE_NAME,
             (unsigned)CONFIG_GATEWAY_BLE_MIN_INTERNAL_BLOCK_KB,
             (unsigned)largest_internal);
    return ESP_OK;
}

esp_err_t ble_gateway_open_window(ble_window_type_t type, uint32_t timeout_s)
{
    if (!s_enabled || !s_ble_mutex) {
        return ESP_ERR_INVALID_STATE;
    }
    if (type != BLE_WINDOW_REMOTE && type != BLE_WINDOW_PHYSICAL) {
        return ESP_ERR_INVALID_ARG;
    }

    uint32_t dur_s = (timeout_s > 0U) ? timeout_s : (uint32_t)CONFIG_GATEWAY_BLE_ADV_TIMEOUT_S;
    int64_t deadline = esp_timer_get_time() + ((int64_t)dur_s * 1000000LL);

    if (xSemaphoreTake(s_ble_mutex, pdMS_TO_TICKS(200)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    /* REMOTE may upgrade to PHYSICAL; PHYSICAL must never be downgraded to REMOTE */
    if (s_window_type == BLE_WINDOW_PHYSICAL && type == BLE_WINDOW_REMOTE) {
        xSemaphoreGive(s_ble_mutex);
        return ESP_ERR_INVALID_STATE;
    }

    s_window_type = type;
    s_window_deadline_us = deadline;
    ble_start_advertising_locked();

    xSemaphoreGive(s_ble_mutex);
    ESP_LOGI(TAG, "BLE window opened: type=%s timeout=%lus",
             ble_gateway_window_to_str(type), (unsigned long)dur_s);
    return ESP_OK;
}

esp_err_t ble_gateway_close_window(void)
{
    if (!s_enabled || !s_ble_mutex) {
        return ESP_OK;
    }

    if (xSemaphoreTake(s_ble_mutex, pdMS_TO_TICKS(200)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    s_window_type = BLE_WINDOW_NONE;
    s_window_deadline_us = 0;
    ble_stop_advertising_locked();
    xSemaphoreGive(s_ble_mutex);

    notify_passkey_display(false, 0U);
    ESP_LOGI(TAG, "BLE maintenance window closed (existing conn preserved)");
    return ESP_OK;
}

esp_err_t ble_gateway_unpair_all(void)
{
    if (!s_enabled || !s_ble_mutex) {
        return ESP_ERR_INVALID_STATE;
    }

    uint16_t handle = BLE_HS_CONN_HANDLE_NONE;
    if (xSemaphoreTake(s_ble_mutex, pdMS_TO_TICKS(200)) == pdTRUE) {
        if (s_connected) {
            handle = s_conn_handle;
        }
        xSemaphoreGive(s_ble_mutex);
    }

    int rc = ble_store_clear();
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_store_clear failed: rc=%d", rc);
        return ESP_FAIL;
    }

    if (handle != BLE_HS_CONN_HANDLE_NONE) {
        (void)ble_gap_terminate(handle, BLE_ERR_REM_USER_CONN_TERM);
    }
    ESP_LOGI(TAG, "All BLE bonds cleared");
    return ESP_OK;
}

bool ble_gateway_is_enabled(void)
{
    return s_enabled;
}

bool ble_gateway_is_connected(void)
{
    bool v = false;
    if (s_enabled && s_ble_mutex && xSemaphoreTake(s_ble_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        v = s_connected;
        xSemaphoreGive(s_ble_mutex);
    }
    return v;
}

bool ble_gateway_is_advertising(void)
{
    bool v = false;
    if (s_enabled && s_ble_mutex && xSemaphoreTake(s_ble_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        v = s_advertising;
        xSemaphoreGive(s_ble_mutex);
    }
    return v;
}

ble_window_type_t ble_gateway_get_window(void)
{
    ble_window_type_t win = BLE_WINDOW_NONE;
    if (s_enabled && s_ble_mutex && xSemaphoreTake(s_ble_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        win = s_window_type;
        xSemaphoreGive(s_ble_mutex);
    }
    return win;
}

uint16_t ble_gateway_get_att_mtu(uint16_t conn_handle)
{
    if (!s_enabled) {
        return 23U;
    }
    uint16_t mtu = ble_att_mtu(conn_handle);
    return (mtu >= 23U) ? mtu : 23U;
}

esp_err_t ble_gateway_update_status(const ble_status_snapshot_t *snap, bool critical)
{
    if (!snap) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_enabled || !s_ble_mutex) {
        return ESP_OK;
    }

    char buf[BLE_NOTIFY_MAX_PAYLOAD + 1U];
    size_t len = 0U;
    bool degraded = false;

    if (xSemaphoreTake(s_ble_mutex, pdMS_TO_TICKS(50)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    s_last_snap = *snap;
    s_has_snap = true;

    if (s_connected && s_cccd_dev_status) {
        uint16_t mtu = ble_att_mtu(s_conn_handle);
        if (ble_prov_format_status_notify(snap, mtu, buf, sizeof(buf), &len, &degraded)) {
            if (critical) {
                (void)ble_notify_sched_push_critical(&s_status_sched, buf, len);
            } else {
                (void)ble_notify_sched_push_periodic(&s_status_sched, buf, len);
            }
        }
    }
    xSemaphoreGive(s_ble_mutex);
    return ESP_OK;
}

esp_err_t ble_gateway_send_prov_status(uint16_t conn_handle,
                                       uint32_t conn_gen,
                                       const char *json,
                                       size_t len)
{
    if (!json || len == 0U) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_enabled || !s_ble_mutex || !s_ctrl_tx_queue) {
        return ESP_OK;
    }

    size_t copy_len = (len > BLE_GW_PROV_STATUS_MAX_LEN) ? BLE_GW_PROV_STATUS_MAX_LEN : len;
    if (xSemaphoreTake(s_ble_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        memcpy(s_prov_status_cache, json, copy_len);
        s_prov_status_cache[copy_len] = '\0';
        s_prov_status_len = copy_len;
        xSemaphoreGive(s_ble_mutex);
    }

    ble_ctrl_tx_item_t item;
    memset(&item, 0, sizeof(item));
    item.kind        = BLE_CTRL_TX_PROV_STATUS;
    item.conn_handle = conn_handle;
    item.conn_gen    = conn_gen;
    item.len         = (uint16_t)((len > BLE_NOTIFY_MAX_PAYLOAD) ? BLE_NOTIFY_MAX_PAYLOAD : len);
    memcpy(item.data, json, item.len);

    return (xQueueSend(s_ctrl_tx_queue, &item, 0) == pdTRUE) ? ESP_OK : ESP_ERR_NO_MEM;
}

esp_err_t ble_gateway_send_ops_ack(uint16_t conn_handle,
                                   uint32_t conn_gen,
                                   const char *ack_json,
                                   size_t ack_len,
                                   const char *result_json,
                                   size_t result_len)
{
    if (!ack_json || ack_len == 0U) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_enabled || !s_ble_mutex || !s_ctrl_tx_queue) {
        return ESP_OK;
    }

    if (result_json && result_len > 0U) {
        size_t store_len = (result_len > BLE_GW_OPS_RESULT_MAX_LEN)
                               ? BLE_GW_OPS_RESULT_MAX_LEN
                               : result_len;
        if (xSemaphoreTake(s_ble_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
            if (s_connected && s_conn_handle == conn_handle && s_conn_gen == conn_gen) {
                memcpy(s_ops_result_cache, result_json, store_len);
                s_ops_result_cache[store_len] = '\0';
                s_ops_result_len = store_len;
                s_ops_result_conn_gen = conn_gen;
            }
            xSemaphoreGive(s_ble_mutex);
        }
    }

    uint32_t seq = (uint32_t)atomic_fetch_add_explicit(&s_ops_ack_seq, 1U, memory_order_acq_rel) + 1U;
    ble_ctrl_tx_item_t item;
    memset(&item, 0, sizeof(item));
    item.kind        = BLE_CTRL_TX_OPS_ACK;
    item.conn_handle = conn_handle;
    item.conn_gen    = conn_gen;
    item.ack_seq     = seq;
    item.len         = (uint16_t)((ack_len > BLE_NOTIFY_MAX_PAYLOAD) ? BLE_NOTIFY_MAX_PAYLOAD : ack_len);
    memcpy(item.data, ack_json, item.len);

    if (xQueueSend(s_ctrl_tx_queue, &item, 0) != pdTRUE) {
        return ESP_ERR_NO_MEM;
    }
    atomic_store_explicit(&s_latest_ops_ack_target_seq, seq, memory_order_release);
    return ESP_OK;
}

esp_err_t ble_gateway_wait_notify_tx(uint32_t timeout_ms)
{
    if (!s_enabled || !s_notify_tx_sem) {
        return ESP_OK;
    }
    uint32_t target = (uint32_t)atomic_load_explicit(&s_latest_ops_ack_target_seq,
                                                     memory_order_acquire);
    int64_t deadline_us = esp_timer_get_time() + ((int64_t)timeout_ms * 1000LL);
    while (1) {
        uint32_t done = (uint32_t)atomic_load_explicit(&s_completed_ops_ack_seq,
                                                       memory_order_acquire);
        if ((int32_t)(done - target) >= 0 || !ble_gateway_is_connected()) {
            return ESP_OK;
        }
        int64_t rem_us = deadline_us - esp_timer_get_time();
        if (rem_us <= 0) {
            return ESP_ERR_TIMEOUT;
        }
        uint32_t rem_ms = (uint32_t)((rem_us + 999LL) / 1000LL);
        uint32_t slice = (rem_ms > 500U) ? 500U : rem_ms;
        (void)xSemaphoreTake(s_notify_tx_sem, pdMS_TO_TICKS(slice));
        (void)esp_task_wdt_reset();
    }
}

UBaseType_t ble_gateway_get_tx_task_hwm(void)
{
    if (!s_enabled || !s_ble_tx_task) {
        return 0;
    }
    return uxTaskGetStackHighWaterMark(s_ble_tx_task);
}

#endif /* CONFIG_GATEWAY_BLE_ENABLE */
