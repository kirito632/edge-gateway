#pragma once

#include "edge_storage.h"
#include "esp_partition.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define FLASH_SECTOR_SIZE    4096U
#define CACHE_ENTRY_SIZE     128U
/* v2 magic: adds monotonic seq_id for wrap-around recovery; 0xA6->0x00 keeps NOR 1->0 bit-clear */
#define CACHE_MAGIC_VALID    0x5A5AA5A6U
#define CACHE_MAGIC_SENT     0x5A5AA500U
#define CACHE_V3_ENTRY_SIZE  32U
#define CACHE_V3_MAGIC_VALID 0x5A5AA5B6U
#define CACHE_V3_MAGIC_SENT  0x5A5AA5B0U
#define SYSLOG_ENTRY_SIZE    64U
/* v2 syslog magic adds monotonic seq_id + truncated boot_id for sector-boundary wrap recovery */
#define SYSLOG_MAGIC_V2      0xA55BU

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint32_t seq_id;
    uint32_t crc32;
    uint32_t timestamp_ms;
    uint16_t data_len;
    uint16_t reserved;
    char     payload[CACHE_ENTRY_SIZE - 20];
} cache_entry_t;

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint32_t seq_id;
    uint32_t crc32;
    uint32_t boot_id;
    uint32_t sample_seq;
    uint32_t timestamp_ms;
    int16_t  temp_x10;
    uint16_t humi_x10;
    uint32_t light_and_flags; /* bits 0..23: light_lux, bit 24: relay, bits 25..31: quality_mask */
} cache_entry_v3_t;

typedef struct __attribute__((packed)) {
    uint16_t magic;
    uint8_t  level;
    uint8_t  boot_id_lo;
    uint32_t seq_id;
    uint32_t timestamp_ms;
    char     msg[SYSLOG_ENTRY_SIZE - 12];
} syslog_entry_t;

_Static_assert(sizeof(cache_entry_t) == CACHE_ENTRY_SIZE, "cache_entry_t size mismatch");
_Static_assert(sizeof(cache_entry_v3_t) == CACHE_V3_ENTRY_SIZE, "cache_entry_v3_t size mismatch");
_Static_assert(sizeof(syslog_entry_t) == SYSLOG_ENTRY_SIZE, "syslog_entry_t size mismatch");

/* Shared core handles owned by edge_storage.c.
 * Lock rule: s_cache_mutex and s_syslog_mutex are strictly independent and must NEVER be nested. */
SemaphoreHandle_t edge_storage_get_cache_mutex(void);
SemaphoreHandle_t edge_storage_get_syslog_mutex(void);
const esp_partition_t *edge_storage_get_log_part(void);

/* Internal lifecycle hooks for edge_config.c */
esp_err_t edge_config_init_lock(void);

/* Internal lifecycle hooks for edge_syslog.c */
esp_err_t edge_syslog_prepare_queue(void);
esp_err_t edge_syslog_start(void);
void edge_syslog_get_init_stats(uint32_t *out_write_off, uint32_t *out_valid_cnt);
uint32_t edge_syslog_inflight_count(void);

/* Stateless codec & validation helpers in edge_cache_v3_codec.c */
bool edge_storage_slot_is_all_ff(const uint8_t *buf, size_t len);
uint32_t edge_seq_diff(uint32_t newer, uint32_t older);
bool edge_seq_is_newer(uint32_t a, uint32_t b);
uint32_t edge_cache_v3_crc(const cache_entry_v3_t *entry);
bool edge_cache_is_magic_valid(uint32_t magic);
bool edge_cache_is_magic_sent(uint32_t magic);
bool edge_cache_is_v2_magic(uint32_t magic);
void edge_cache_encode_v3_entry(const edge_telemetry_record_t *rec,
                                uint32_t seq_id,
                                cache_entry_v3_t *out);
void edge_cache_decode_v3_entry(const cache_entry_v3_t *in,
                                edge_telemetry_record_t *out);

#ifdef __cplusplus
}
#endif
