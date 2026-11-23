#pragma once

#include <stdbool.h>
#include <stddef.h>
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
 * @brief Publish a JSON payload to the given MQTT topic (QoS 1).
 */
esp_err_t net_mqtt_publish(const char *topic, const char *payload);

#ifdef __cplusplus
}
#endif
