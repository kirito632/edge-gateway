#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "edge_ota.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Runtime accessors injected into cmd_handler from app orchestration.
 */
typedef struct {
    uint32_t (*get_poll_interval_ms)(void);
    void (*set_poll_interval_ms)(uint32_t ms);
    const char *(*get_reset_reason_str)(void);
    bool (*is_coredump_part_found)(void);
    uint32_t (*get_sensor_stack_hwm_bytes)(void);
    uint32_t (*get_mqtt_live_stack_hwm_bytes)(void);
    uint32_t (*get_mqtt_upload_stack_hwm_bytes)(void);
    edge_ota_done_cb_t ota_done_cb;
    void *ota_done_ctx;
} cmd_handler_ctx_t;

/**
 * @brief Initialize the downlink command queue and runtime context.
 */
esp_err_t cmd_handler_init(const cmd_handler_ctx_t *ctx);

/**
 * @brief MQTT downlink callback that enqueues incoming command JSON for Core 0 processing.
 */
void cmd_handler_on_mqtt_cmd(const char *topic, const char *payload, size_t len);

/**
 * @brief Publish a serialized JSON ACK synchronously with QoS 1 PUBACK verification.
 */
void cmd_handler_publish_ack(const char *ack_json);

/**
 * @brief Drain and execute all queued downlink commands, resetting TWDT per command.
 */
void cmd_handler_process_pending(void);

#ifdef __cplusplus
}
#endif
