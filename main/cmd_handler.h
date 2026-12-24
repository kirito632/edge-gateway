#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "ble_gateway.h"
#include "edge_ota.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Command ingress source. MUST ONLY be populated by the ingress entry function
 *        (cmd_handler_on_mqtt_cmd / cmd_handler_on_ble_cmd) and NEVER parsed from JSON.
 */
typedef enum {
    CMD_SRC_MQTT = 0,
    CMD_SRC_BLE  = 1,
} cmd_source_t;

typedef struct {
    bool     valid;
    char     task[16];
    uint32_t pc;
    uint32_t cause;
} cmd_coredump_summary_t;

/**
 * @brief Runtime accessors and decoupled callbacks injected into cmd_handler from app orchestration.
 */
typedef struct {
    uint32_t (*get_poll_interval_ms)(void);
    void (*set_poll_interval_ms)(uint32_t ms);
    const char *(*get_reset_reason_str)(void);
    bool (*is_coredump_part_found)(void);
    bool (*get_coredump_summary)(cmd_coredump_summary_t *out);
    uint32_t (*get_sensor_stack_hwm_bytes)(void);
    uint32_t (*get_mqtt_live_stack_hwm_bytes)(void);
    uint32_t (*get_mqtt_upload_stack_hwm_bytes)(void);
    uint32_t (*get_prov_worker_stack_hwm_bytes)(void);
    uint32_t (*get_ble_tx_stack_hwm_bytes)(void);
    bool (*is_prov_active)(void);
    const char *(*get_prov_state_str)(void);
    esp_err_t (*request_net_reset)(void);
    esp_err_t (*open_ble_remote_window)(uint32_t timeout_s);
    esp_err_t (*close_ble_window)(void);
    esp_err_t (*unpair_ble_all)(void);
    esp_err_t (*send_ble_ops_ack)(uint16_t conn_handle,
                                  uint32_t conn_gen,
                                  const char *ack_json,
                                  size_t ack_len,
                                  const char *result_json,
                                  size_t result_len);
    esp_err_t (*wait_ble_notify_tx)(uint32_t timeout_ms);
    edge_ota_done_cb_t ota_done_cb;
    void *ota_done_ctx;
} cmd_handler_ctx_t;

/**
 * @brief Initialize the downlink command queue and runtime context.
 */
esp_err_t cmd_handler_init(const cmd_handler_ctx_t *ctx);

/**
 * @brief Start the dedicated Core 0 high-priority downlink command task (cmd_task).
 */
esp_err_t cmd_handler_start(void);

/**
 * @brief MQTT downlink callback that enqueues incoming command JSON for Core 0 processing.
 */
void cmd_handler_on_mqtt_cmd(const char *topic, const char *payload, size_t len);

/**
 * @brief Non-blocking BLE Ops Command ingress.
 *
 * @return ESP_OK when enqueued, ESP_ERR_NO_MEM when queue is full (caller returns
 *         BLE_ATT_ERR_INSUFFICIENT_RES), ESP_ERR_INVALID_ARG on bad length/pointer,
 *         or ESP_ERR_INVALID_STATE if cmd_handler is not initialized.
 */
esp_err_t cmd_handler_on_ble_cmd(const char *payload,
                                 size_t len,
                                 uint16_t conn_handle,
                                 uint32_t conn_gen,
                                 ble_window_type_t window_type);

/**
 * @brief Publish a serialized JSON ACK asynchronously with QoS 1 enqueue.
 */
void cmd_handler_publish_ack(const char *ack_json);

/**
 * @brief Return true once cmd_task has executed at least one loop iteration.
 */
bool cmd_handler_is_alive(void);

/**
 * @brief Return minimum free stack space (bytes) ever remaining for cmd_task.
 */
uint32_t cmd_handler_get_stack_hwm_bytes(void);

#ifdef __cplusplus
}
#endif
