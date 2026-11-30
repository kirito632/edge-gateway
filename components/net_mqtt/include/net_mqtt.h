#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize NVS, Wi-Fi STA (supports open networks like Wokwi-GUEST) and ESP-MQTT client.
 */
esp_err_t net_mqtt_start(const char *ssid, const char *password,
                         const char *broker_uri, const char *client_id);

/**
 * @brief Return true if Wi-Fi has obtained an IPv4 address.
 */
bool net_mqtt_is_wifi_connected(void);

/**
 * @brief Return true if both Wi-Fi and MQTT broker connection are active (and not in simulated offline).
 */
bool net_mqtt_is_connected(void);

/**
 * @brief Return true if at least one MQTT protocol ACK (SUBACK or PUBACK) has been received
 *        during the current connection (used by end-to-end OTA self-test).
 */
bool net_mqtt_has_broker_ack(void);

/**
 * @brief Return true if system wall-clock time has been synchronized via SNTP.
 */
bool net_mqtt_is_time_synced(void);

/**
 * @brief Return current Unix epoch time in seconds if SNTP is synced, or 0 if not synced.
 */
int64_t net_mqtt_get_epoch_sec(void);

/**
 * @brief Toggle simulated network disconnect (for testing Flash ring-buffer cache & backfill).
 */
void net_mqtt_set_sim_offline(bool offline);

/**
 * @brief Return true if simulated network disconnect is currently active.
 */
bool net_mqtt_is_sim_offline(void);

/**
 * @brief Copy current IPv4 address string (or "0.0.0.0" if disconnected) into buf.
 */
void net_mqtt_get_ip_str(char *buf, size_t len);

/**
 * @brief Callback invoked when a payload arrives on the subscribed command topic.
 */
typedef void (*net_mqtt_cmd_cb_t)(const char *topic, const char *payload, size_t len);

/**
 * @brief Register command topic and handler callback (auto-subscribed on connect/reconnect).
 */
esp_err_t net_mqtt_set_cmd_handler(const char *cmd_topic, net_mqtt_cmd_cb_t cb);

/**
 * @brief Publish a JSON payload to the given MQTT topic (QoS 1, asynchronous enqueue).
 */
esp_err_t net_mqtt_publish(const char *topic, const char *payload);

/**
 * @brief Publish a JSON payload with QoS 0 (non-blocking, fire-and-forget for live snapshots).
 *
 * Bypasses s_pub_mutex and PUBACK waiting so live telemetry is never blocked by history backfill.
 */
esp_err_t net_mqtt_publish_qos0(const char *topic, const char *payload);

/**
 * @brief Publish a JSON payload with QoS 1 and block until broker PUBACK or timeout/disconnect.
 *
 * @return ESP_OK on confirmed PUBACK, ESP_ERR_TIMEOUT on timeout,
 *         ESP_ERR_INVALID_STATE if disconnected before PUBACK, or ESP_FAIL on enqueue error.
 */
esp_err_t net_mqtt_publish_qos1_sync(const char *topic, const char *payload, uint32_t timeout_ms);

#ifdef __cplusplus
}
#endif
