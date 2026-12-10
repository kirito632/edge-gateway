#include <stdbool.h>
#include <stdint.h>
#include "freertos/FreeRTOS.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "driver/gpio.h"
#include "driver/uart.h"
#include "sdkconfig.h"

#include "modbus_rtu.h"
#include "edge_storage.h"
#include "edge_ota.h"
#include "net_mqtt.h"
#include "gateway_ui.h"
#include "cmd_auth.h"
#include "cmd_handler.h"
#include "telemetry_service.h"
#include "ota_self_test.h"

static const char *TAG = "app_main";

#define RELAY_SLAVE_ADDR      0x01
#define RELAY_REG_ADDR        0x0010

static esp_reset_reason_t s_reset_reason        = ESP_RST_UNKNOWN;
static bool               s_coredump_part_found = false;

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

static const char *get_reset_reason_str_cb(void)
{
    return reset_reason_to_str(s_reset_reason);
}

static bool is_coredump_part_found_cb(void)
{
    return s_coredump_part_found;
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
    if (cd_part) {
        s_coredump_part_found = true;
        ESP_LOGI(TAG, "Coredump partition ready: '%s' @ 0x%lx (%lu KB)",
                 cd_part->label, (unsigned long)cd_part->address,
                 (unsigned long)(cd_part->size / 1024U));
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
            (void)modbus_write_single_register(RELAY_SLAVE_ADDR, RELAY_REG_ADDR, 1);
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
        .get_poll_interval_ms           = telemetry_service_get_poll_interval_ms,
        .set_poll_interval_ms           = telemetry_service_set_poll_interval_ms,
        .get_reset_reason_str           = get_reset_reason_str_cb,
        .is_coredump_part_found         = is_coredump_part_found_cb,
        .get_sensor_stack_hwm_bytes     = telemetry_service_get_sensor_stack_hwm_bytes,
        .get_mqtt_live_stack_hwm_bytes  = telemetry_service_get_mqtt_live_stack_hwm_bytes,
        .get_mqtt_upload_stack_hwm_bytes = telemetry_service_get_mqtt_upload_stack_hwm_bytes,
        .ota_done_cb                    = ota_self_test_on_ota_done,
        .ota_done_ctx                   = NULL,
    };
    ESP_ERROR_CHECK(cmd_handler_init(&cmd_ctx));
    ESP_ERROR_CHECK(telemetry_service_init(initial_poll_ms, ota_self_test_tick));

    ESP_ERROR_CHECK(net_mqtt_set_cmd_handler(CONFIG_GATEWAY_MQTT_CMD_TOPIC, cmd_handler_on_mqtt_cmd));

    ESP_ERROR_CHECK(net_mqtt_start(CONFIG_GATEWAY_WIFI_SSID,
                                   CONFIG_GATEWAY_WIFI_PASSWORD,
                                   CONFIG_GATEWAY_MQTT_URI,
                                   CONFIG_GATEWAY_MQTT_CLIENT_ID));

#if CONFIG_GATEWAY_UI_ENABLE
    gateway_ui_set_toggle_sim_offline_cb(telemetry_service_ui_toggle_sim_offline);
    ESP_ERROR_CHECK(gateway_ui_init());
#endif

    ESP_ERROR_CHECK(cmd_handler_start());
    ESP_ERROR_CHECK(telemetry_service_start());

    ESP_LOGI(TAG, "All gateway tasks started (Core 1: sensor/UI, Core 0: Wi-Fi/MQTT cmd+live+history/Flash)");
}
