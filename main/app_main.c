#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "driver/gpio.h"
#include "driver/uart.h"
#include "sdkconfig.h"
#if CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH && CONFIG_ESP_COREDUMP_DATA_FORMAT_ELF
#include "esp_core_dump.h"
#endif

#include "ble_gateway.h"
#include "modbus_rtu.h"
#include "edge_storage.h"
#include "edge_ota.h"
#include "net_mqtt.h"
#include "gateway_ui.h"
#include "cmd_auth.h"
#include "cmd_handler.h"
#include "prov_worker.h"
#include "telemetry_service.h"
#include "ota_self_test.h"

static const char *TAG = "app_main";

static esp_reset_reason_t     s_reset_reason        = ESP_RST_UNKNOWN;
static bool                   s_coredump_part_found = false;
static cmd_coredump_summary_t s_coredump_summary    = {0};

static const char *reset_reason_to_str(esp_reset_reason_t reason)
{
    switch (reason) {
    case ESP_RST_POWERON:    return "poweron";
    case ESP_RST_EXT:        return "ext";
    case ESP_RST_SW:         return "sw";
    case ESP_RST_PANIC:      return "panic";
    case ESP_RST_INT_WDT:    return "int_wdt";
    case ESP_RST_TASK_WDT:   return "task_wdt";
    case ESP_RST_WDT:        return "wdt";
    case ESP_RST_DEEPSLEEP:  return "deepsleep";
    case ESP_RST_BROWNOUT:   return "brownout";
    case ESP_RST_SDIO:       return "sdio";
    case ESP_RST_USB:        return "usb";
    case ESP_RST_JTAG:       return "jtag";
    case ESP_RST_EFUSE:      return "efuse";
    case ESP_RST_PWR_GLITCH: return "pwr_glitch";
    case ESP_RST_CPU_LOCKUP: return "cpu_lockup";
    default:                 return "unknown";
    }
}

static bool is_abnormal_reset_reason(esp_reset_reason_t reason)
{
    return reason == ESP_RST_PANIC ||
           reason == ESP_RST_INT_WDT ||
           reason == ESP_RST_TASK_WDT ||
           reason == ESP_RST_WDT ||
           reason == ESP_RST_BROWNOUT ||
           reason == ESP_RST_PWR_GLITCH ||
           reason == ESP_RST_CPU_LOCKUP;
}

/* Only reset reasons that actually write a fresh coredump to Flash (excludes brownout/pwr_glitch) */
static bool is_crash_reset_reason(esp_reset_reason_t reason)
{
    return reason == ESP_RST_PANIC ||
           reason == ESP_RST_INT_WDT ||
           reason == ESP_RST_TASK_WDT ||
           reason == ESP_RST_WDT ||
           reason == ESP_RST_CPU_LOCKUP;
}

static const char *get_reset_reason_str_cb(void)
{
    return reset_reason_to_str(s_reset_reason);
}

static bool is_coredump_part_found_cb(void)
{
    return s_coredump_part_found;
}

static bool get_coredump_summary_cb(cmd_coredump_summary_t *out)
{
    if (!out) {
        return false;
    }
    *out = s_coredump_summary;
    return s_coredump_summary.valid;
}

static uint32_t get_ble_tx_stack_hwm_bytes_cb(void)
{
    return (uint32_t)(ble_gateway_get_tx_task_hwm() * sizeof(StackType_t));
}

static esp_err_t open_ble_remote_window_cb(uint32_t timeout_s)
{
    return ble_gateway_open_window(BLE_WINDOW_REMOTE, timeout_s);
}

static esp_err_t on_ble_ops_cmd_cb(const char *json,
                                   size_t len,
                                   uint16_t conn_handle,
                                   uint32_t conn_gen,
                                   ble_window_type_t window_type,
                                   void *ctx)
{
    (void)ctx;
    return cmd_handler_on_ble_cmd(json, len, conn_handle, conn_gen, window_type);
}

static void on_ble_passkey_display_cb(bool show, uint32_t passkey, void *ctx)
{
    (void)ctx;
#if CONFIG_GATEWAY_UI_ENABLE
    if (show) {
        gateway_ui_show_passkey(passkey);
    } else {
        gateway_ui_clear_passkey();
    }
#else
    (void)show;
    (void)passkey;
#endif
}

void app_main(void)
{
    int64_t boot_time_us = esp_timer_get_time();

    ESP_LOGI(TAG, "==============================================");
    ESP_LOGI(TAG, " ESP32-S3 Industrial Edge Gateway Starting...");
    ESP_LOGI(TAG, "==============================================");

    edge_storage_set_ota_pending_verify(edge_ota_is_pending_verify());
    ESP_ERROR_CHECK(edge_storage_init());
    (void)cmd_auth_init();

    s_reset_reason = esp_reset_reason();
    const char *rst_str = reset_reason_to_str(s_reset_reason);
    ESP_LOGI(TAG, "Reset reason: %s (%d)", rst_str, (int)s_reset_reason);
    edge_syslog_writef(is_abnormal_reset_reason(s_reset_reason) ? GW_LOG_WARN : GW_LOG_INFO,
                       "Reset: %s", rst_str);

    const esp_partition_t *cd_part = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_COREDUMP, NULL);
    memset(&s_coredump_summary, 0, sizeof(s_coredump_summary));
    if (cd_part) {
        s_coredump_part_found = true;
        ESP_LOGI(TAG, "Coredump partition ready: '%s' @ 0x%lx (%lu KB)",
                 cd_part->label, (unsigned long)cd_part->address,
                 (unsigned long)(cd_part->size / 1024U));
#if CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH && CONFIG_ESP_COREDUMP_DATA_FORMAT_ELF
        if (esp_core_dump_image_check() == ESP_OK) {
            esp_core_dump_summary_t *sum = calloc(1, sizeof(*sum));
            if (sum) {
                if (esp_core_dump_get_summary(sum) == ESP_OK) {
                    s_coredump_summary.valid = true;
                    strncpy(s_coredump_summary.task, sum->exc_task,
                            sizeof(s_coredump_summary.task) - 1U);
                    s_coredump_summary.task[sizeof(s_coredump_summary.task) - 1U] = '\0';
                    s_coredump_summary.pc    = sum->exc_pc;
                    s_coredump_summary.cause = sum->ex_info.exc_cause;
                    ESP_LOGW(TAG, "Flash coredump found: task='%s' pc=0x%08lx cause=%lu",
                             s_coredump_summary.task,
                             (unsigned long)s_coredump_summary.pc,
                             (unsigned long)s_coredump_summary.cause);
                    if (is_crash_reset_reason(s_reset_reason)) {
                        edge_syslog_writef(GW_LOG_ERROR, "Crash %s pc=0x%08lx c=%lu",
                                           s_coredump_summary.task,
                                           (unsigned long)s_coredump_summary.pc,
                                           (unsigned long)s_coredump_summary.cause);
                    }
                }
                free(sum);
            }
        }
#endif
    } else {
        s_coredump_part_found = false;
        ESP_LOGW(TAG, "Coredump partition not found (legacy partition table?) - flash coredump disabled");
        edge_syslog_write(GW_LOG_WARN, "No coredump partition");
    }

    edge_ota_info_t ota_info;
    edge_ota_get_info(&ota_info);
    ESP_LOGI(TAG, "Firmware: v%s | Partition: %s | OTA state: %s | Rollback: %s",
             ota_info.fw_version, ota_info.partition_label,
             ota_info.ota_state_str, ota_info.rollback_available ? "available" : "none");
    edge_syslog_writef(GW_LOG_INFO, "Boot %s v%s (%s)",
                       ota_info.partition_label, ota_info.fw_version, ota_info.ota_state_str);

    ESP_ERROR_CHECK(modbus_rtu_init(UART_NUM_1,
                                    CONFIG_GATEWAY_RS485_TX_PIN,
                                    CONFIG_GATEWAY_RS485_RX_PIN,
                                    CONFIG_GATEWAY_RS485_BAUD));

    uint32_t initial_poll_ms = GW_CFG_POLL_INTERVAL_DEFAULT_MS;
    gateway_config_t cfg;
    if (edge_config_load(&cfg) == ESP_OK) {
        initial_poll_ms = cfg.poll_interval_ms;
        if (cfg.relay_state) {
            modbus_set_desired_relay_state(true);
        }
        edge_syslog_writef(GW_LOG_INFO, "CFG: %lums relay=%d",
                           (unsigned long)initial_poll_ms,
                           modbus_get_relay_state() ? 1 : 0);
    }

#if !CONFIG_GATEWAY_UI_ENABLE && (CONFIG_GATEWAY_SIM_OFFLINE_SW_PIN >= 0)
    gpio_config_t sw_cfg = {
        .pin_bit_mask = (1ULL << CONFIG_GATEWAY_SIM_OFFLINE_SW_PIN),
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&sw_cfg));
#endif

    const ota_self_test_ctx_t ota_ctx = {
        .boot_time_us         = boot_time_us,
        .is_sensor_alive      = telemetry_service_is_sensor_alive,
        .is_mqtt_live_alive   = telemetry_service_is_mqtt_live_alive,
        .is_mqtt_upload_alive = telemetry_service_is_mqtt_upload_alive,
        .is_cmd_alive         = cmd_handler_is_alive,
        .publish_ack          = cmd_handler_publish_ack,
    };
    ESP_ERROR_CHECK(ota_self_test_init(&ota_ctx));

    const cmd_handler_ctx_t cmd_ctx = {
        .get_poll_interval_ms            = telemetry_service_get_poll_interval_ms,
        .set_poll_interval_ms            = telemetry_service_set_poll_interval_ms,
        .get_reset_reason_str            = get_reset_reason_str_cb,
        .is_coredump_part_found          = is_coredump_part_found_cb,
        .get_coredump_summary            = get_coredump_summary_cb,
        .get_sensor_stack_hwm_bytes      = telemetry_service_get_sensor_stack_hwm_bytes,
        .get_mqtt_live_stack_hwm_bytes   = telemetry_service_get_mqtt_live_stack_hwm_bytes,
        .get_mqtt_upload_stack_hwm_bytes = telemetry_service_get_mqtt_upload_stack_hwm_bytes,
        .get_prov_worker_stack_hwm_bytes = prov_worker_get_stack_hwm_bytes,
        .get_ble_tx_stack_hwm_bytes      = get_ble_tx_stack_hwm_bytes_cb,
        .is_prov_active                  = prov_worker_is_active,
        .get_prov_state_str              = prov_worker_get_state_str,
        .request_net_reset               = prov_worker_request_net_reset,
        .open_ble_remote_window          = open_ble_remote_window_cb,
        .close_ble_window                = ble_gateway_close_window,
        .unpair_ble_all                  = ble_gateway_unpair_all,
        .send_ble_ops_ack                = ble_gateway_send_ops_ack,
        .wait_ble_notify_tx              = ble_gateway_wait_notify_tx,
        .ota_done_cb                     = ota_self_test_on_ota_done,
        .ota_done_ctx                    = NULL,
    };
    ESP_ERROR_CHECK(cmd_handler_init(&cmd_ctx));
    ESP_ERROR_CHECK(telemetry_service_init(initial_poll_ms, ota_self_test_tick));
    telemetry_service_set_ble_status_cb(ble_gateway_update_status);

    ESP_ERROR_CHECK(net_mqtt_set_cmd_handler(CONFIG_GATEWAY_MQTT_CMD_TOPIC, cmd_handler_on_mqtt_cmd));

    const char *wifi_ssid = CONFIG_GATEWAY_WIFI_SSID;
    const char *wifi_pass = CONFIG_GATEWAY_WIFI_PASSWORD;
    const char *mqtt_uri  = CONFIG_GATEWAY_MQTT_URI;
    const char *mqtt_cid  = CONFIG_GATEWAY_MQTT_CLIENT_ID;
    const char *mqtt_user = CONFIG_GATEWAY_MQTT_USERNAME;
    const char *mqtt_pass = CONFIG_GATEWAY_MQTT_PASSWORD;
    gateway_net_config_t net_cfg;
    bool has_persisted_net_cfg = (edge_net_config_load(&net_cfg) == ESP_OK);
    if (has_persisted_net_cfg) {
        if (net_cfg.has_wifi && net_cfg.wifi_ssid[0] != '\0') {
            wifi_ssid = net_cfg.wifi_ssid;
            wifi_pass = net_cfg.wifi_pass;
        }
        if (net_cfg.has_mqtt && net_cfg.mqtt.uri[0] != '\0') {
            mqtt_uri = net_cfg.mqtt.uri;
            if (net_cfg.mqtt.client_id[0] != '\0') {
                mqtt_cid = net_cfg.mqtt.client_id;
            }
            /* Unconditionally override Kconfig MQTT credentials (including "") to prevent leaking defaults */
            mqtt_user = net_cfg.mqtt.username;
            mqtt_pass = net_cfg.mqtt.password;
        }
        ESP_LOGI(TAG, "Using persisted gw_net config (SSID=%s, broker=%s, mqtt_auth=%s)",
                 wifi_ssid, mqtt_uri, (mqtt_user[0] != '\0') ? "YES" : "NO");
    } else {
        ESP_LOGI(TAG, "No persisted gw_net config, using compile-time defaults (SSID=%s, broker=%s)",
                 wifi_ssid, mqtt_uri);
    }

    prov_net_snapshot_t init_snap;
    memset(&init_snap, 0, sizeof(init_snap));
    init_snap.has_wifi = true;
    init_snap.has_mqtt = true;
    strncpy(init_snap.ssid, wifi_ssid, sizeof(init_snap.ssid) - 1U);
    strncpy(init_snap.pass, wifi_pass, sizeof(init_snap.pass) - 1U);
    strncpy(init_snap.mqtt_uri, mqtt_uri, sizeof(init_snap.mqtt_uri) - 1U);
    strncpy(init_snap.mqtt_client_id, mqtt_cid, sizeof(init_snap.mqtt_client_id) - 1U);
    strncpy(init_snap.mqtt_username, mqtt_user, sizeof(init_snap.mqtt_username) - 1U);
    strncpy(init_snap.mqtt_password, mqtt_pass, sizeof(init_snap.mqtt_password) - 1U);
    ESP_ERROR_CHECK(prov_worker_init(&init_snap));
    memset(&init_snap, 0, sizeof(init_snap));

    ESP_ERROR_CHECK(net_mqtt_start_ex(wifi_ssid, wifi_pass, mqtt_uri, mqtt_cid, mqtt_user, mqtt_pass));
    memset(&net_cfg, 0, sizeof(net_cfg));

#if CONFIG_GATEWAY_UI_ENABLE
    gateway_ui_set_toggle_sim_offline_cb(telemetry_service_ui_toggle_sim_offline);
    gateway_ui_set_maint_window_cb(prov_worker_request_physical_window);
    ESP_ERROR_CHECK(gateway_ui_init());
#endif

    const ble_gateway_config_t ble_cfg = {
        .prov_submit_cb     = prov_worker_submit_from_ble,
        .ops_cmd_cb         = on_ble_ops_cmd_cb,
        .passkey_display_cb = on_ble_passkey_display_cb,
        .cb_ctx             = NULL,
#ifdef CONFIG_ESP_HTTPS_OTA_ALLOW_HTTP
        .tls_only_uri       = false,
#else
        .tls_only_uri       = true,
#endif
        .notify_min_ms      = 0U,
    };
    esp_err_t ble_err = ble_gateway_init(&ble_cfg);
    if (ble_err != ESP_OK) {
        ESP_LOGW(TAG, "BLE gateway skipped (%s); continuing without BLE", esp_err_to_name(ble_err));
        edge_syslog_writef(GW_LOG_WARN, "BLE skipped: %s", esp_err_to_name(ble_err));
    }

    ESP_ERROR_CHECK(cmd_handler_start());
    ESP_ERROR_CHECK(telemetry_service_start());
    ESP_ERROR_CHECK(prov_worker_start());

    if (ble_gateway_is_enabled() && !has_persisted_net_cfg) {
        ESP_LOGI(TAG, "First boot without gw_net -> opening BLE PHYSICAL provisioning window");
        (void)ble_gateway_open_window(BLE_WINDOW_PHYSICAL, 0U);
    }

    ESP_LOGI(TAG, "All gateway tasks started (Core 1: sensor/UI, Core 0: Wi-Fi/MQTT/BLE cmd+live+history+prov)");
}
