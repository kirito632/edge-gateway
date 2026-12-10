#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Fixed-size ring buffer of recently received MQTT PUBACK msg_ids.
 *
 * Replaces the single-slot s_last_puback_msg_id guard so concurrent async QoS1
 * PUBACKs (e.g. cmd_ack bursts) or late PUBACKs from a timed-out publish cannot
 * overwrite the early PUBACK of an in-flight synchronous history publish.
 *
 * Callers must protect all operations with s_puback_lock.
 */
#define NET_MQTT_PUBACK_RING_SIZE 16U

typedef struct {
    int      ids[NET_MQTT_PUBACK_RING_SIZE];
    uint32_t head;
} net_mqtt_puback_ring_t;

static inline void net_mqtt_puback_ring_reset(net_mqtt_puback_ring_t *ring)
{
    if (!ring) {
        return;
    }
    for (size_t i = 0; i < NET_MQTT_PUBACK_RING_SIZE; i++) {
        ring->ids[i] = -1;
    }
    ring->head = 0U;
}

static inline void net_mqtt_puback_ring_record(net_mqtt_puback_ring_t *ring, int msg_id)
{
    if (!ring || msg_id <= 0) {
        return;
    }
    ring->ids[ring->head] = msg_id;
    ring->head = (ring->head + 1U) % NET_MQTT_PUBACK_RING_SIZE;
}

static inline bool net_mqtt_puback_ring_consume(net_mqtt_puback_ring_t *ring, int msg_id)
{
    if (!ring || msg_id <= 0) {
        return false;
    }
    for (size_t i = 0; i < NET_MQTT_PUBACK_RING_SIZE; i++) {
        if (ring->ids[i] == msg_id) {
            ring->ids[i] = -1;
            return true;
        }
    }
    return false;
}

#ifdef __cplusplus
}
#endif
