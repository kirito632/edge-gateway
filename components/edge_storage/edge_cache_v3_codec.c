#include "storage_internal.h"
#include "esp_rom_crc.h"
#include <string.h>

bool edge_storage_slot_is_all_ff(const uint8_t *buf, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        if (buf[i] != 0xFFU) {
            return false;
        }
    }
    return true;
}

uint32_t edge_cache_v3_crc(const cache_entry_v3_t *entry)
{
    const uint8_t *body = ((const uint8_t *)entry) + 12U;
    return esp_rom_crc32_le(0, body, (uint32_t)(sizeof(*entry) - 12U));
}

bool edge_cache_is_magic_valid(uint32_t magic)
{
    return (magic == CACHE_MAGIC_VALID || magic == CACHE_V3_MAGIC_VALID);
}

bool edge_cache_is_magic_sent(uint32_t magic)
{
    return (magic == CACHE_MAGIC_SENT || magic == CACHE_V3_MAGIC_SENT);
}

bool edge_cache_is_v2_magic(uint32_t magic)
{
    return (magic == CACHE_MAGIC_VALID || magic == CACHE_MAGIC_SENT);
}

void edge_cache_encode_v3_entry(const edge_telemetry_record_t *rec,
                                uint32_t seq_id,
                                cache_entry_v3_t *out)
{
    memset(out, 0xFF, sizeof(*out));
    out->magic        = 0xFFFFFFFFU;
    out->seq_id       = seq_id;
    out->boot_id      = rec->boot_id;
    out->sample_seq   = rec->seq;
    out->timestamp_ms = rec->timestamp_ms;

    float t10 = rec->temperature * 10.0f;
    int32_t t_round = (t10 >= 0.0f) ? (int32_t)(t10 + 0.5f) : (int32_t)(t10 - 0.5f);
    if (t_round < -32768) t_round = -32768;
    if (t_round > 32767)  t_round = 32767;
    out->temp_x10 = (int16_t)t_round;

    float h10 = rec->humidity * 10.0f;
    int32_t h_round = (h10 >= 0.0f) ? (int32_t)(h10 + 0.5f) : 0;
    if (h_round > 65535) h_round = 65535;
    out->humi_x10 = (uint16_t)h_round;

    float l = rec->light_lux;
    uint32_t lux = (l >= 0.0f) ? (uint32_t)(l + 0.5f) : 0U;
    if (lux > 0xFFFFFFU) lux = 0xFFFFFFU;

    out->light_and_flags = (lux & 0xFFFFFFU) |
                           (rec->relay_state ? (1U << 24) : 0U) |
                           (((uint32_t)rec->quality_mask & 0x7FU) << 25);
    out->crc32 = edge_cache_v3_crc(out);
}

void edge_cache_decode_v3_entry(const cache_entry_v3_t *in,
                                edge_telemetry_record_t *out)
{
    out->boot_id      = in->boot_id;
    out->seq          = in->sample_seq;
    out->timestamp_ms = in->timestamp_ms;
    out->temperature  = (float)in->temp_x10 / 10.0f;
    out->humidity     = (float)in->humi_x10 / 10.0f;
    out->light_lux    = (float)(in->light_and_flags & 0xFFFFFFU);
    out->relay_state  = ((in->light_and_flags >> 24) & 0x01U) != 0U;
    out->quality_mask = (uint8_t)((in->light_and_flags >> 25) & 0x7FU);
}
