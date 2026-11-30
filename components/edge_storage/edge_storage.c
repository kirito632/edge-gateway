#include "edge_storage.h"
#include "esp_partition.h"
#include "esp_rom_crc.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_task_wdt.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "edge_storage";

#define NVS_NS_CFG           "gw_cfg"
#define NVS_KEY_POLL_MS      "poll_ms"
#define NVS_KEY_RELAY        "relay"
/* Separate NVS namespace so factory_reset ("gw_cfg") never resets monotonic boot_id */
#define NVS_NS_SYS           "gw_sys"
#define NVS_KEY_BOOT_ID      "boot_id"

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
#define SYSLOG_QUEUE_DEPTH   32U
#define SYSLOG_BATCH_MAX     8U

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

typedef struct {
    gw_log_level_t level;
    uint32_t       timestamp_ms;
    char           msg[SYSLOG_ENTRY_SIZE - 12];
} syslog_queue_item_t;

_Static_assert(sizeof(cache_entry_t) == CACHE_ENTRY_SIZE, "cache_entry_t size mismatch");
_Static_assert(sizeof(cache_entry_v3_t) == CACHE_V3_ENTRY_SIZE, "cache_entry_v3_t size mismatch");
_Static_assert(sizeof(syslog_entry_t) == SYSLOG_ENTRY_SIZE, "syslog_entry_t size mismatch");

static const esp_partition_t *s_cache_part = NULL;
static const esp_partition_t *s_log_part   = NULL;
static SemaphoreHandle_t s_flash_mutex     = NULL;
static SemaphoreHandle_t s_cfg_mutex       = NULL;
static QueueHandle_t     s_log_queue       = NULL;
static TaskHandle_t      s_log_task        = NULL;

static uint32_t s_cache_write_off     = 0;
static uint32_t s_cache_read_off      = 0;
static uint32_t s_cache_pending_cnt   = 0;
static uint32_t s_cache_next_seq      = 1;
static uint32_t s_cache_total_pushed    = 0;
static uint32_t s_cache_total_drained   = 0;
static uint32_t s_cache_corrupt_cnt     = 0;
static bool     s_cache_v3_active       = false;
static uint32_t s_cache_last_scan_bytes = 0;
static uint32_t s_cache_last_scan_us    = 0;

static uint32_t s_log_write_off = 0;
static uint32_t s_log_valid_cnt = 0;
static uint32_t s_log_next_seq  = 1;
static bool     s_log_wrapped   = false;
static uint32_t s_boot_id       = 0;
static uint32_t s_log_drop_cnt  = 0;
static volatile bool s_log_writer_busy = false;

static bool slot_is_all_ff(const uint8_t *buf, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        if (buf[i] != 0xFFU) {
            return false;
        }
    }
    return true;
}

static void init_persistent_boot_id(void)
{
    uint32_t boot_id = 0;
    nvs_handle_t h = 0;
    esp_err_t err = nvs_open(NVS_NS_SYS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Failed to open NVS namespace '%s' for boot_id (%s), fallback=1",
                 NVS_NS_SYS, esp_err_to_name(err));
        s_boot_id = 1U;
        return;
    }

    (void)nvs_get_u32(h, NVS_KEY_BOOT_ID, &boot_id);
    boot_id = (boot_id >= 0xFFFFFFFEU) ? 1U : (boot_id + 1U);

    err = nvs_set_u32(h, NVS_KEY_BOOT_ID, boot_id);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Failed to persist boot_id=%lu (%s)",
                 (unsigned long)boot_id, esp_err_to_name(err));
    }
    s_boot_id = boot_id;
}

static bool is_ota_pending_verify(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (!running) {
        return false;
    }
    esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;
    if (esp_ota_get_state_partition(running, &state) == ESP_OK) {
        return (state == ESP_OTA_IMG_PENDING_VERIFY);
    }
    return false;
}

static uint32_t cache_v3_crc(const cache_entry_v3_t *entry)
{
    const uint8_t *body = ((const uint8_t *)entry) + 12U;
    return esp_rom_crc32_le(0, body, (uint32_t)(sizeof(*entry) - 12U));
}

static bool is_cache_magic_valid(uint32_t magic)
{
    return (magic == CACHE_MAGIC_VALID || magic == CACHE_V3_MAGIC_VALID);
}

static bool is_cache_magic_sent(uint32_t magic)
{
    return (magic == CACHE_MAGIC_SENT || magic == CACHE_V3_MAGIC_SENT);
}

static bool is_cache_v2_magic(uint32_t magic)
{
    return (magic == CACHE_MAGIC_VALID || magic == CACHE_MAGIC_SENT);
}

static void encode_v3_entry(const edge_telemetry_record_t *rec, uint32_t seq_id, cache_entry_v3_t *out)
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
    out->crc32 = cache_v3_crc(out);
}

static void decode_v3_entry(const cache_entry_v3_t *in, edge_telemetry_record_t *out)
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

typedef struct {
    bool     has_valid;
    bool     has_v2_valid;
    uint32_t valid_cnt;
    uint32_t min_valid_seq;
    uint32_t min_valid_off;
    bool     has_any;
    uint32_t max_seq;
    uint32_t max_seq_off;
} sector_scan_res_t;

static void fine_scan_cache_sector(uint32_t sec_off,
                                   uint32_t slot_size,
                                   const uint8_t *sector_buf,
                                   sector_scan_res_t *res)
{
    memset(res, 0, sizeof(*res));
    for (uint32_t pos = 0; pos < FLASH_SECTOR_SIZE; pos += slot_size) {
        uint32_t off = sec_off + pos;
        const uint8_t *raw = sector_buf + pos;
        uint32_t magic = 0;
        uint32_t seq_id = 0;
        memcpy(&magic, raw, sizeof(magic));
        memcpy(&seq_id, raw + 4U, sizeof(seq_id));

        bool is_valid = is_cache_magic_valid(magic);
        bool is_sent  = is_cache_magic_sent(magic);
        if ((!is_valid && !is_sent) || seq_id == 0 || seq_id == 0xFFFFFFFFU) {
            continue;
        }
        if (!res->has_any || seq_id > res->max_seq) {
            res->max_seq     = seq_id;
            res->max_seq_off = off;
            res->has_any     = true;
        }
        if (is_valid) {
            bool crc_ok = false;
            if (magic == CACHE_MAGIC_VALID && slot_size == CACHE_ENTRY_SIZE) {
                const cache_entry_t *e2 = (const cache_entry_t *)raw;
                bool len_ok = (e2->data_len > 0U && e2->data_len < sizeof(e2->payload));
                crc_ok = len_ok && (esp_rom_crc32_le(0, (const uint8_t *)e2->payload, e2->data_len) == e2->crc32);
            } else if (magic == CACHE_V3_MAGIC_VALID && slot_size == CACHE_V3_ENTRY_SIZE) {
                const cache_entry_v3_t *e3 = (const cache_entry_v3_t *)raw;
                crc_ok = (cache_v3_crc(e3) == e3->crc32);
            }
            if (!crc_ok) {
                continue;
            }
            if (magic == CACHE_MAGIC_VALID) {
                res->has_v2_valid = true;
            }
            if (!res->has_valid || seq_id < res->min_valid_seq) {
                res->min_valid_seq = seq_id;
                res->min_valid_off = off;
                res->has_valid     = true;
            }
            res->valid_cnt++;
        }
    }
}

static void scan_cache_partition(void)
{
    int64_t t_start = esp_timer_get_time();
    uint32_t scan_bytes = 0;
    uint32_t num_sectors = s_cache_part->size / FLASH_SECTOR_SIZE;

    uint32_t *sec_seq   = calloc(num_sectors, sizeof(uint32_t));
    uint32_t *sec_magic = calloc(num_sectors, sizeof(uint32_t));
    uint8_t  *sec_buf   = malloc(FLASH_SECTOR_SIZE);
    if (!sec_seq || !sec_magic || !sec_buf) {
        free(sec_seq);
        free(sec_magic);
        free(sec_buf);
        ESP_LOGE(TAG, "Failed to allocate scan buffers for cache partition");
        return;
    }

    bool     has_any       = false;
    uint32_t tail_sec      = 0;
    uint32_t tail_sec_seq  = 0;

    bool     has_valid_hd  = false;
    uint32_t min_valid_sec = 0;
    uint32_t min_valid_seq = 0;

    /* Pass 1: Read only the 32B header of slot 0 in each 4KB sector */
    for (uint32_t s = 0; s < num_sectors; s++) {
        uint8_t hdr[CACHE_V3_ENTRY_SIZE];
        if (esp_partition_read(s_cache_part, s * FLASH_SECTOR_SIZE, hdr, sizeof(hdr)) != ESP_OK) {
            break;
        }
        scan_bytes += sizeof(hdr);

        uint32_t magic = 0;
        uint32_t seq_id = 0;
        memcpy(&magic, hdr, sizeof(magic));
        memcpy(&seq_id, hdr + 4U, sizeof(seq_id));

        if ((!is_cache_magic_valid(magic) && !is_cache_magic_sent(magic)) ||
            seq_id == 0 || seq_id == 0xFFFFFFFFU) {
            continue;
        }
        sec_seq[s]   = seq_id;
        sec_magic[s] = magic;

        if (!has_any || seq_id > tail_sec_seq) {
            tail_sec     = s;
            tail_sec_seq = seq_id;
            has_any      = true;
        }
        if (is_cache_magic_valid(magic)) {
            if (!has_valid_hd || seq_id < min_valid_seq) {
                min_valid_sec = s;
                min_valid_seq = seq_id;
                has_valid_hd  = true;
            }
        }
    }

    bool pending_verify = is_ota_pending_verify();

    if (!has_any) {
        uint8_t slot0[CACHE_ENTRY_SIZE];
        bool slot0_dirty = false;
        if (esp_partition_read(s_cache_part, 0, slot0, sizeof(slot0)) == ESP_OK) {
            scan_bytes += sizeof(slot0);
            slot0_dirty = !slot_is_all_ff(slot0, sizeof(slot0));
        }
        free(sec_seq);
        free(sec_magic);
        free(sec_buf);

        s_cache_write_off       = slot0_dirty ? (FLASH_SECTOR_SIZE % s_cache_part->size) : 0U;
        s_cache_read_off        = s_cache_write_off;
        s_cache_pending_cnt     = 0;
        s_cache_next_seq        = 1;
        s_cache_v3_active       = !pending_verify;
        s_cache_last_scan_bytes = scan_bytes;
        s_cache_last_scan_us    = (uint32_t)(esp_timer_get_time() - t_start);
        return;
    }

    /* Find the latest SENT-head sector before min_valid_sec (the only SENT sector that can be partially acked) */
    bool     has_sent_cand = false;
    uint32_t sent_cand_sec = 0;
    uint32_t sent_cand_seq = 0;
    for (uint32_t s = 0; s < num_sectors; s++) {
        if (sec_seq[s] != 0 && is_cache_magic_sent(sec_magic[s])) {
            if ((!has_valid_hd || sec_seq[s] < min_valid_seq) &&
                (!has_sent_cand || sec_seq[s] > sent_cand_seq)) {
                sent_cand_sec = s;
                sent_cand_seq = sec_seq[s];
                has_sent_cand = true;
            }
        }
    }

    /* Pass 2: Fine-scan tail sector (always) and sent candidate sector (if distinct) */
    uint32_t tail_slot_sz = is_cache_v2_magic(sec_magic[tail_sec]) ? CACHE_ENTRY_SIZE : CACHE_V3_ENTRY_SIZE;
    sector_scan_res_t tail_res = {0};
    if (esp_partition_read(s_cache_part, tail_sec * FLASH_SECTOR_SIZE, sec_buf, FLASH_SECTOR_SIZE) == ESP_OK) {
        scan_bytes += FLASH_SECTOR_SIZE;
        fine_scan_cache_sector(tail_sec * FLASH_SECTOR_SIZE, tail_slot_sz, sec_buf, &tail_res);
    }

    sector_scan_res_t sent_res = {0};
    if (has_sent_cand && sent_cand_sec != tail_sec) {
        uint32_t sent_slot_sz = is_cache_v2_magic(sec_magic[sent_cand_sec]) ? CACHE_ENTRY_SIZE : CACHE_V3_ENTRY_SIZE;
        if (esp_partition_read(s_cache_part, sent_cand_sec * FLASH_SECTOR_SIZE, sec_buf, FLASH_SECTOR_SIZE) == ESP_OK) {
            scan_bytes += FLASH_SECTOR_SIZE;
            fine_scan_cache_sector(sent_cand_sec * FLASH_SECTOR_SIZE, sent_slot_sz, sec_buf, &sent_res);
        }
    }

    /* Aggregate pending count and v2 presence across full VALID-head intermediate sectors */
    uint32_t pending_count = tail_res.valid_cnt + sent_res.valid_cnt;
    bool     has_v2_valid  = tail_res.has_v2_valid || sent_res.has_v2_valid;

    for (uint32_t s = 0; s < num_sectors; s++) {
        if (s == tail_sec || (has_sent_cand && s == sent_cand_sec)) {
            continue;
        }
        if (sec_seq[s] != 0 && is_cache_magic_valid(sec_magic[s])) {
            uint32_t sz = (sec_magic[s] == CACHE_MAGIC_VALID) ? CACHE_ENTRY_SIZE : CACHE_V3_ENTRY_SIZE;
            pending_count += FLASH_SECTOR_SIZE / sz;
            if (sec_magic[s] == CACHE_MAGIC_VALID) {
                has_v2_valid = true;
            }
        }
    }

    uint32_t read_off = 0;
    if (sent_res.has_valid) {
        read_off = sent_res.min_valid_off;
    } else if (has_valid_hd) {
        read_off = (min_valid_sec == tail_sec && tail_res.has_valid)
                       ? tail_res.min_valid_off
                       : (min_valid_sec * FLASH_SECTOR_SIZE);
    } else if (tail_res.has_valid) {
        read_off = tail_res.min_valid_off;
    }

    uint32_t write_off = (tail_res.max_seq_off + tail_slot_sz) % s_cache_part->size;
    uint32_t next_seq  = (tail_res.max_seq >= 0xFFFFFFFEU) ? 1U : (tail_res.max_seq + 1U);

    /* Check entire slot for 0xFF so half-written uncommitted slots (magic==0xFFFFFFFF) are skipped */
    if ((write_off % FLASH_SECTOR_SIZE) != 0) {
        uint8_t next_slot[CACHE_ENTRY_SIZE];
        if (esp_partition_read(s_cache_part, write_off, next_slot, tail_slot_sz) == ESP_OK) {
            scan_bytes += tail_slot_sz;
            if (!slot_is_all_ff(next_slot, tail_slot_sz)) {
                write_off = (((write_off / FLASH_SECTOR_SIZE) + 1U) * FLASH_SECTOR_SIZE) % s_cache_part->size;
            }
        }
    }

    free(sec_seq);
    free(sec_magic);
    free(sec_buf);

    s_cache_write_off   = write_off;
    s_cache_next_seq    = next_seq;
    s_cache_pending_cnt = pending_count;
    s_cache_read_off    = (pending_count > 0) ? read_off : write_off;

    if (pending_count == 0) {
        s_cache_v3_active = !pending_verify;
        if (s_cache_v3_active && tail_slot_sz == CACHE_ENTRY_SIZE &&
            (s_cache_write_off % FLASH_SECTOR_SIZE) != 0) {
            s_cache_write_off = (((s_cache_write_off / FLASH_SECTOR_SIZE) + 1U) * FLASH_SECTOR_SIZE) %
                                s_cache_part->size;
            s_cache_read_off = s_cache_write_off;
        }
    } else {
        s_cache_v3_active = (!has_v2_valid && !pending_verify && tail_slot_sz == CACHE_V3_ENTRY_SIZE);
    }

    s_cache_last_scan_bytes = scan_bytes;
    s_cache_last_scan_us    = (uint32_t)(esp_timer_get_time() - t_start);
}

static void scan_syslog_partition(void)
{
    uint8_t *sector_buf = malloc(FLASH_SECTOR_SIZE);
    if (!sector_buf) {
        ESP_LOGE(TAG, "Failed to allocate scan buffer for syslog partition");
        return;
    }

    bool     has_any     = false;
    uint32_t max_seq     = 0;
    uint32_t max_seq_off = 0;
    uint32_t valid_cnt   = 0;

    for (uint32_t sec = 0; sec < s_log_part->size; sec += FLASH_SECTOR_SIZE) {
        if (esp_partition_read(s_log_part, sec, sector_buf, FLASH_SECTOR_SIZE) != ESP_OK) {
            break;
        }
        for (uint32_t pos = 0; pos < FLASH_SECTOR_SIZE; pos += SYSLOG_ENTRY_SIZE) {
            uint32_t off = sec + pos;
            const syslog_entry_t *entry = (const syslog_entry_t *)(sector_buf + pos);
            if (entry->magic != SYSLOG_MAGIC_V2 || entry->seq_id == 0 || entry->seq_id == 0xFFFFFFFFU) {
                continue;
            }
            valid_cnt++;
            if (!has_any || entry->seq_id > max_seq) {
                max_seq     = entry->seq_id;
                max_seq_off = off;
                has_any     = true;
            }
        }
    }

    if (!has_any) {
        free(sector_buf);
        s_log_write_off = 0;
        s_log_valid_cnt = 0;
        s_log_next_seq  = 1;
        s_log_wrapped   = false;
        return;
    }

    uint32_t write_off = (max_seq_off + SYSLOG_ENTRY_SIZE) % s_log_part->size;
    s_log_next_seq = (max_seq >= 0xFFFFFFFEU) ? 1U : (max_seq + 1U);

    if ((write_off % FLASH_SECTOR_SIZE) != 0) {
        uint8_t next_slot[SYSLOG_ENTRY_SIZE];
        if (esp_partition_read(s_log_part, write_off, next_slot, sizeof(next_slot)) == ESP_OK &&
            !slot_is_all_ff(next_slot, sizeof(next_slot))) {
            write_off = (((write_off / FLASH_SECTOR_SIZE) + 1U) * FLASH_SECTOR_SIZE) %
                        s_log_part->size;
        }
    }

    bool wrapped = (write_off == 0);
    if (!wrapped) {
        for (uint32_t sec = (write_off / FLASH_SECTOR_SIZE) * FLASH_SECTOR_SIZE;
             sec < s_log_part->size && !wrapped;
             sec += FLASH_SECTOR_SIZE) {
            if (esp_partition_read(s_log_part, sec, sector_buf, FLASH_SECTOR_SIZE) != ESP_OK) {
                break;
            }
            for (uint32_t pos = 0; pos < FLASH_SECTOR_SIZE; pos += SYSLOG_ENTRY_SIZE) {
                uint32_t off = sec + pos;
                if (off < write_off) {
                    continue;
                }
                const syslog_entry_t *entry = (const syslog_entry_t *)(sector_buf + pos);
                if (entry->magic == SYSLOG_MAGIC_V2 && entry->seq_id != 0 && entry->seq_id != 0xFFFFFFFFU) {
                    wrapped = true;
                    break;
                }
            }
        }
    }

    free(sector_buf);

    s_log_write_off = write_off;
    s_log_valid_cnt = valid_cnt;
    s_log_wrapped   = wrapped;
}

static void syslog_writer_task(void *arg);

esp_err_t edge_storage_init(void)
{
    esp_err_t nvs_ret = nvs_flash_init();
    if (nvs_ret == ESP_ERR_NVS_NO_FREE_PAGES || nvs_ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS partition needs erase (%s), reinitializing...", esp_err_to_name(nvs_ret));
        nvs_ret = nvs_flash_erase();
        if (nvs_ret != ESP_OK) {
            return nvs_ret;
        }
        nvs_ret = nvs_flash_init();
    }
    if (nvs_ret != ESP_OK) {
        ESP_LOGE(TAG, "nvs_flash_init failed: %s", esp_err_to_name(nvs_ret));
        return nvs_ret;
    }

    if (!s_flash_mutex) {
        s_flash_mutex = xSemaphoreCreateMutex();
        if (!s_flash_mutex) {
            return ESP_ERR_NO_MEM;
        }
    }
    if (!s_cfg_mutex) {
        s_cfg_mutex = xSemaphoreCreateMutex();
        if (!s_cfg_mutex) {
            return ESP_ERR_NO_MEM;
        }
    }
    if (!s_log_queue) {
        s_log_queue = xQueueCreate(SYSLOG_QUEUE_DEPTH, sizeof(syslog_queue_item_t));
        if (!s_log_queue) {
            return ESP_ERR_NO_MEM;
        }
    } else {
        /* Discard stale un-flushed RAM items across simulated reboots */
        syslog_queue_item_t stale;
        while (xQueueReceive(s_log_queue, &stale, 0) == pdTRUE) {
        }
    }
    s_log_drop_cnt    = 0;
    s_log_writer_busy = false;

    s_cache_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x80, "cache");
    s_log_part   = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x81, "syslog");
    if (!s_cache_part || !s_log_part) {
        ESP_LOGE(TAG, "Custom Flash partitions (cache/syslog) not found");
        return ESP_ERR_NOT_FOUND;
    }

    init_persistent_boot_id();
    scan_cache_partition();
    scan_syslog_partition();

    if (!s_log_task) {
        if (xTaskCreatePinnedToCore(syslog_writer_task, "syslog_wr", 3072, NULL, 2, &s_log_task, 0) != pdPASS) {
            ESP_LOGE(TAG, "Failed to create syslog_wr task");
            return ESP_ERR_NO_MEM;
        }
    }

    ESP_LOGI(TAG, "Storage ready: boot_id=%lu cache(w=%lu, r=%lu, pending=%lu, next_seq=%lu) syslog(w=%lu, cnt=%lu)",
             (unsigned long)s_boot_id,
             (unsigned long)s_cache_write_off, (unsigned long)s_cache_read_off,
             (unsigned long)s_cache_pending_cnt, (unsigned long)s_cache_next_seq,
             (unsigned long)s_log_write_off, (unsigned long)s_log_valid_cnt);
    return ESP_OK;
}

uint32_t edge_storage_get_boot_id(void)
{
    return s_boot_id;
}

static esp_err_t prepare_cache_write_slot_locked(uint32_t slot_size, bool *out_was_empty)
{
    if (s_cache_write_off + slot_size > s_cache_part->size) {
        s_cache_write_off = 0;
    }

    bool was_empty = (s_cache_pending_cnt == 0);
    *out_was_empty = was_empty;

    if ((s_cache_write_off % FLASH_SECTOR_SIZE) != 0) {
        uint8_t cur_slot[CACHE_ENTRY_SIZE];
        if (esp_partition_read(s_cache_part, s_cache_write_off, cur_slot, slot_size) == ESP_OK &&
            !slot_is_all_ff(cur_slot, slot_size)) {
            s_cache_write_off = (((s_cache_write_off / FLASH_SECTOR_SIZE) + 1U) * FLASH_SECTOR_SIZE) %
                                s_cache_part->size;
        }
    }

    if ((s_cache_write_off % FLASH_SECTOR_SIZE) == 0) {
        /* If overwriting unread data in this sector, advance read pointer past this sector */
        if (!was_empty &&
            s_cache_read_off >= s_cache_write_off &&
            s_cache_read_off < s_cache_write_off + FLASH_SECTOR_SIZE) {
            uint32_t dropped = (s_cache_write_off + FLASH_SECTOR_SIZE - s_cache_read_off) / slot_size;
            s_cache_pending_cnt = (s_cache_pending_cnt > dropped) ? (s_cache_pending_cnt - dropped) : 0;
            s_cache_read_off = s_cache_write_off + FLASH_SECTOR_SIZE;
            if (s_cache_read_off >= s_cache_part->size) {
                s_cache_read_off = 0;
            }
        }
        esp_err_t err = esp_partition_erase_range(s_cache_part, s_cache_write_off, FLASH_SECTOR_SIZE);
        if (err != ESP_OK) {
            return err;
        }
    }
    return ESP_OK;
}

static esp_err_t cache_push_v2_locked(const char *json, size_t len)
{
    bool was_empty = false;
    esp_err_t err = prepare_cache_write_slot_locked(CACHE_ENTRY_SIZE, &was_empty);
    if (err != ESP_OK) {
        return err;
    }

    cache_entry_t entry;
    memset(&entry, 0xFF, sizeof(entry));
    entry.magic        = 0xFFFFFFFFU;
    entry.seq_id       = s_cache_next_seq;
    entry.timestamp_ms = (uint32_t)(esp_timer_get_time() / 1000ULL);
    entry.data_len     = (uint16_t)len;
    entry.reserved     = 0;
    memcpy(entry.payload, json, len);
    entry.payload[len] = '\0';
    entry.crc32        = esp_rom_crc32_le(0, (const uint8_t *)entry.payload, len);

    /* Two-phase atomic commit: phase 1 writes metadata+payload, phase 2 commits magic */
    const uint8_t *body_ptr = ((const uint8_t *)&entry) + sizeof(entry.magic);
    err = esp_partition_write(s_cache_part,
                              s_cache_write_off + sizeof(entry.magic),
                              body_ptr,
                              sizeof(entry) - sizeof(entry.magic));
    if (err == ESP_OK) {
        uint32_t valid_magic = CACHE_MAGIC_VALID;
        err = esp_partition_write(s_cache_part, s_cache_write_off, &valid_magic, sizeof(valid_magic));
    }
    if (err == ESP_OK) {
        if (was_empty) {
            s_cache_read_off = s_cache_write_off;
        }
        s_cache_write_off += CACHE_ENTRY_SIZE;
        if (s_cache_write_off >= s_cache_part->size) {
            s_cache_write_off = 0;
        }
        s_cache_next_seq = (s_cache_next_seq >= 0xFFFFFFFEU) ? 1U : (s_cache_next_seq + 1U);
        s_cache_pending_cnt++;
        s_cache_total_pushed++;
    }
    return err;
}

static esp_err_t cache_push_v3_locked(const edge_telemetry_record_t *rec)
{
    bool was_empty = false;
    esp_err_t err = prepare_cache_write_slot_locked(CACHE_V3_ENTRY_SIZE, &was_empty);
    if (err != ESP_OK) {
        return err;
    }

    cache_entry_v3_t entry;
    encode_v3_entry(rec, s_cache_next_seq, &entry);

    const uint8_t *body_ptr = ((const uint8_t *)&entry) + sizeof(entry.magic);
    err = esp_partition_write(s_cache_part,
                              s_cache_write_off + sizeof(entry.magic),
                              body_ptr,
                              sizeof(entry) - sizeof(entry.magic));
    if (err == ESP_OK) {
        uint32_t valid_magic = CACHE_V3_MAGIC_VALID;
        err = esp_partition_write(s_cache_part, s_cache_write_off, &valid_magic, sizeof(valid_magic));
    }
    if (err == ESP_OK) {
        if (was_empty) {
            s_cache_read_off = s_cache_write_off;
        }
        s_cache_write_off += CACHE_V3_ENTRY_SIZE;
        if (s_cache_write_off >= s_cache_part->size) {
            s_cache_write_off = 0;
        }
        s_cache_next_seq = (s_cache_next_seq >= 0xFFFFFFFEU) ? 1U : (s_cache_next_seq + 1U);
        s_cache_pending_cnt++;
        s_cache_total_pushed++;
    }
    return err;
}

esp_err_t edge_cache_push(const char *json, size_t len)
{
    if (!json || len == 0 || len >= sizeof(((cache_entry_t *)0)->payload)) {
        return ESP_ERR_INVALID_ARG;
    }

    xSemaphoreTake(s_flash_mutex, portMAX_DELAY);
    esp_err_t err = cache_push_v2_locked(json, len);
    xSemaphoreGive(s_flash_mutex);
    return err;
}

esp_err_t edge_cache_push_record(const edge_telemetry_record_t *rec)
{
    if (!rec || !s_cache_part || !s_flash_mutex) {
        return ESP_ERR_INVALID_ARG;
    }

    xSemaphoreTake(s_flash_mutex, portMAX_DELAY);

    /* Upgrade to v3 at sector boundary once v2 is drained and firmware is confirmed valid */
    if (!s_cache_v3_active && s_cache_pending_cnt == 0 && !is_ota_pending_verify()) {
        if ((s_cache_write_off % FLASH_SECTOR_SIZE) != 0) {
            s_cache_write_off = (((s_cache_write_off / FLASH_SECTOR_SIZE) + 1U) * FLASH_SECTOR_SIZE) %
                                s_cache_part->size;
            s_cache_read_off = s_cache_write_off;
        }
        s_cache_v3_active = true;
    }

    esp_err_t err;
    if (!s_cache_v3_active) {
        char json[sizeof(((cache_entry_t *)0)->payload)];
        int n = snprintf(json, sizeof(json),
                         "{\"boot\":%lu,\"seq\":%lu,\"temp\":%.1f,\"humi\":%.1f,"
                         "\"light\":%.0f,\"relay\":%d,\"ts\":%lu,\"q\":%u}",
                         (unsigned long)rec->boot_id,
                         (unsigned long)rec->seq,
                         rec->temperature,
                         rec->humidity,
                         rec->light_lux,
                         rec->relay_state ? 1 : 0,
                         (unsigned long)rec->timestamp_ms,
                         (unsigned)rec->quality_mask);
        if (n <= 0 || (size_t)n >= sizeof(json)) {
            xSemaphoreGive(s_flash_mutex);
            return ESP_ERR_INVALID_SIZE;
        }
        err = cache_push_v2_locked(json, (size_t)n);
    } else {
        err = cache_push_v3_locked(rec);
    }

    xSemaphoreGive(s_flash_mutex);
    return err;
}

bool edge_cache_has_data(void)
{
    xSemaphoreTake(s_flash_mutex, portMAX_DELAY);
    bool has = (s_cache_pending_cnt > 0);
    xSemaphoreGive(s_flash_mutex);
    return has;
}

uint32_t edge_cache_pending_count(void)
{
    xSemaphoreTake(s_flash_mutex, portMAX_DELAY);
    uint32_t cnt = s_cache_pending_cnt;
    xSemaphoreGive(s_flash_mutex);
    return cnt;
}

uint32_t edge_cache_total_pushed(void)
{
    xSemaphoreTake(s_flash_mutex, portMAX_DELAY);
    uint32_t cnt = s_cache_total_pushed;
    xSemaphoreGive(s_flash_mutex);
    return cnt;
}

uint32_t edge_cache_total_drained(void)
{
    xSemaphoreTake(s_flash_mutex, portMAX_DELAY);
    uint32_t cnt = s_cache_total_drained;
    xSemaphoreGive(s_flash_mutex);
    return cnt;
}

uint32_t edge_cache_corrupt_count(void)
{
    xSemaphoreTake(s_flash_mutex, portMAX_DELAY);
    uint32_t cnt = s_cache_corrupt_cnt;
    xSemaphoreGive(s_flash_mutex);
    return cnt;
}

static void invalidate_corrupt_cache_slot(uint32_t slot_off)
{
    uint32_t sent_magic = CACHE_MAGIC_SENT;
    esp_err_t werr = esp_partition_write(s_cache_part, slot_off, &sent_magic, sizeof(sent_magic));
    if (werr != ESP_OK) {
        ESP_LOGE(TAG, "Failed to invalidate corrupt cache slot at off=%lu (%s)",
                 (unsigned long)slot_off, esp_err_to_name(werr));
    }
    s_cache_corrupt_cnt++;
}

esp_err_t edge_cache_peek(char *out_json, size_t max_len, size_t *out_len)
{
    if (!out_json || !out_len) return ESP_ERR_INVALID_ARG;

    xSemaphoreTake(s_flash_mutex, portMAX_DELAY);
    if (s_cache_pending_cnt == 0) {
        xSemaphoreGive(s_flash_mutex);
        return ESP_ERR_NOT_FOUND;
    }

    uint32_t max_slots = s_cache_part->size / CACHE_ENTRY_SIZE;
    cache_entry_t entry;

    for (uint32_t step = 0; step < max_slots && s_cache_pending_cnt > 0; step++) {
        esp_err_t err = esp_partition_read(s_cache_part, s_cache_read_off, &entry, sizeof(entry));
        if (err != ESP_OK) {
            xSemaphoreGive(s_flash_mutex);
            return err;
        }

        if (entry.magic == CACHE_MAGIC_SENT) {
            /* Skip already logically-deleted slot without decrementing pending count */
            s_cache_read_off = (s_cache_read_off + CACHE_ENTRY_SIZE) % s_cache_part->size;
            continue;
        }

        if (entry.magic != CACHE_MAGIC_VALID || entry.data_len == 0 ||
            entry.data_len >= sizeof(entry.payload)) {
            if (entry.magic == CACHE_MAGIC_VALID) {
                invalidate_corrupt_cache_slot(s_cache_read_off);
            }
            s_cache_read_off = (s_cache_read_off + CACHE_ENTRY_SIZE) % s_cache_part->size;
            if (s_cache_pending_cnt > 0) s_cache_pending_cnt--;
            xSemaphoreGive(s_flash_mutex);
            return ESP_ERR_INVALID_STATE;
        }

        if (entry.data_len >= max_len) {
            xSemaphoreGive(s_flash_mutex);
            return ESP_ERR_INVALID_SIZE;
        }

        uint32_t calc_crc = esp_rom_crc32_le(0, (const uint8_t *)entry.payload, entry.data_len);
        if (calc_crc != entry.crc32) {
            invalidate_corrupt_cache_slot(s_cache_read_off);
            s_cache_read_off = (s_cache_read_off + CACHE_ENTRY_SIZE) % s_cache_part->size;
            if (s_cache_pending_cnt > 0) s_cache_pending_cnt--;
            xSemaphoreGive(s_flash_mutex);
            return ESP_ERR_INVALID_CRC;
        }

        memcpy(out_json, entry.payload, entry.data_len);
        out_json[entry.data_len] = '\0';
        *out_len = entry.data_len;

        xSemaphoreGive(s_flash_mutex);
        return ESP_OK;
    }

    s_cache_pending_cnt = 0;
    xSemaphoreGive(s_flash_mutex);
    return ESP_ERR_NOT_FOUND;
}

esp_err_t edge_cache_ack(void)
{
    xSemaphoreTake(s_flash_mutex, portMAX_DELAY);
    if (s_cache_pending_cnt == 0) {
        xSemaphoreGive(s_flash_mutex);
        return ESP_ERR_NOT_FOUND;
    }

    uint32_t sent_magic = CACHE_MAGIC_SENT;
    esp_err_t err = esp_partition_write(s_cache_part, s_cache_read_off, &sent_magic, sizeof(sent_magic));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "edge_cache_ack write failed at off=%lu (%s)",
                 (unsigned long)s_cache_read_off, esp_err_to_name(err));
    }
    s_cache_read_off = (s_cache_read_off + CACHE_ENTRY_SIZE) % s_cache_part->size;
    if (s_cache_pending_cnt > 0) {
        s_cache_pending_cnt--;
    }
    s_cache_total_drained++;

    xSemaphoreGive(s_flash_mutex);
    return err;
}

esp_err_t edge_cache_peek_batch(edge_telemetry_record_t *out_recs, size_t max_count, size_t *out_count)
{
    if (!out_recs || max_count == 0 || !out_count) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_count = 0;

    xSemaphoreTake(s_flash_mutex, portMAX_DELAY);
    if (s_cache_pending_cnt == 0) {
        xSemaphoreGive(s_flash_mutex);
        return ESP_ERR_NOT_FOUND;
    }
    if (!s_cache_v3_active) {
        xSemaphoreGive(s_flash_mutex);
        return ESP_ERR_NOT_SUPPORTED;
    }

    uint32_t max_slots = s_cache_part->size / CACHE_V3_ENTRY_SIZE;
    uint32_t off       = s_cache_read_off;
    size_t   collected = 0;
    cache_entry_v3_t entry;

    for (uint32_t step = 0; step < max_slots && collected < max_count && s_cache_pending_cnt > 0; step++) {
        esp_err_t err = esp_partition_read(s_cache_part, off, &entry, sizeof(entry));
        if (err != ESP_OK) {
            break;
        }
        if (entry.magic == CACHE_V3_MAGIC_SENT) {
            off = (off + CACHE_V3_ENTRY_SIZE) % s_cache_part->size;
            if (collected == 0) {
                s_cache_read_off = off;
            }
            continue;
        }
        if (entry.magic != CACHE_V3_MAGIC_VALID) {
            if (collected == 0) {
                s_cache_read_off = (off + CACHE_V3_ENTRY_SIZE) % s_cache_part->size;
                if (s_cache_pending_cnt > 0) s_cache_pending_cnt--;
                off = s_cache_read_off;
                continue;
            }
            break;
        }
        if (cache_v3_crc(&entry) != entry.crc32) {
            invalidate_corrupt_cache_slot(off);
            if (s_cache_pending_cnt > 0) s_cache_pending_cnt--;
            off = (off + CACHE_V3_ENTRY_SIZE) % s_cache_part->size;
            if (collected == 0) {
                s_cache_read_off = off;
            }
            continue;
        }

        decode_v3_entry(&entry, &out_recs[collected]);
        collected++;
        off = (off + CACHE_V3_ENTRY_SIZE) % s_cache_part->size;
    }

    *out_count = collected;
    xSemaphoreGive(s_flash_mutex);
    return (collected > 0) ? ESP_OK : ESP_ERR_NOT_FOUND;
}

esp_err_t edge_cache_ack_n(size_t count)
{
    if (count == 0) {
        return ESP_OK;
    }

    xSemaphoreTake(s_flash_mutex, portMAX_DELAY);
    if (s_cache_pending_cnt == 0) {
        xSemaphoreGive(s_flash_mutex);
        return ESP_ERR_NOT_FOUND;
    }

    uint32_t slot_sz   = s_cache_v3_active ? CACHE_V3_ENTRY_SIZE : CACHE_ENTRY_SIZE;
    uint32_t sent_val  = s_cache_v3_active ? CACHE_V3_MAGIC_SENT : CACHE_MAGIC_SENT;
    uint32_t valid_val = s_cache_v3_active ? CACHE_V3_MAGIC_VALID : CACHE_MAGIC_VALID;
    uint32_t max_slots = s_cache_part->size / slot_sz;

    size_t acked = 0;
    esp_err_t last_err = ESP_OK;

    for (uint32_t step = 0; step < max_slots && acked < count && s_cache_pending_cnt > 0; step++) {
        uint32_t magic = 0;
        esp_err_t rerr = esp_partition_read(s_cache_part, s_cache_read_off, &magic, sizeof(magic));
        if (rerr != ESP_OK) {
            last_err = rerr;
            break;
        }
        if (magic == sent_val) {
            s_cache_read_off = (s_cache_read_off + slot_sz) % s_cache_part->size;
            continue;
        }
        if (magic != valid_val) {
            s_cache_read_off = (s_cache_read_off + slot_sz) % s_cache_part->size;
            if (s_cache_pending_cnt > 0) s_cache_pending_cnt--;
            continue;
        }

        esp_err_t werr = esp_partition_write(s_cache_part, s_cache_read_off, &sent_val, sizeof(sent_val));
        if (werr != ESP_OK) {
            ESP_LOGE(TAG, "edge_cache_ack_n write failed at off=%lu (%s)",
                     (unsigned long)s_cache_read_off, esp_err_to_name(werr));
            last_err = werr;
        }
        s_cache_read_off = (s_cache_read_off + slot_sz) % s_cache_part->size;
        if (s_cache_pending_cnt > 0) {
            s_cache_pending_cnt--;
        }
        s_cache_total_drained++;
        acked++;
    }

    xSemaphoreGive(s_flash_mutex);
    return last_err;
}

bool edge_cache_is_v3_active(void)
{
    if (!s_flash_mutex) return false;
    xSemaphoreTake(s_flash_mutex, portMAX_DELAY);
    bool active = s_cache_v3_active;
    xSemaphoreGive(s_flash_mutex);
    return active;
}

uint32_t edge_cache_last_scan_bytes(void)
{
    return s_cache_last_scan_bytes;
}

uint32_t edge_cache_last_scan_us(void)
{
    return s_cache_last_scan_us;
}

static esp_err_t syslog_write_one_locked(const syslog_queue_item_t *item)
{
    if (s_log_write_off + SYSLOG_ENTRY_SIZE > s_log_part->size) {
        s_log_write_off = 0;
        s_log_wrapped = true;
    }
    if ((s_log_write_off % FLASH_SECTOR_SIZE) == 0) {
        if (s_log_wrapped) {
            uint32_t per_sector = FLASH_SECTOR_SIZE / SYSLOG_ENTRY_SIZE;
            s_log_valid_cnt = (s_log_valid_cnt > per_sector) ? (s_log_valid_cnt - per_sector) : 0;
        }
        esp_err_t err = esp_partition_erase_range(s_log_part, s_log_write_off, FLASH_SECTOR_SIZE);
        if (err != ESP_OK) {
            return err;
        }
    }

    syslog_entry_t entry;
    memset(&entry, 0xFF, sizeof(entry));
    entry.magic        = SYSLOG_MAGIC_V2;
    entry.level        = (uint8_t)item->level;
    entry.boot_id_lo   = (uint8_t)(s_boot_id & 0xFFU);
    entry.seq_id       = s_log_next_seq;
    entry.timestamp_ms = item->timestamp_ms;
    strncpy(entry.msg, item->msg, sizeof(entry.msg) - 1);
    entry.msg[sizeof(entry.msg) - 1] = '\0';

    esp_err_t err = esp_partition_write(s_log_part, s_log_write_off, &entry, sizeof(entry));
    if (err == ESP_OK) {
        s_log_write_off += SYSLOG_ENTRY_SIZE;
        if (s_log_write_off >= s_log_part->size) {
            s_log_write_off = 0;
            s_log_wrapped = true;
        }
        s_log_next_seq = (s_log_next_seq >= 0xFFFFFFFEU) ? 1U : (s_log_next_seq + 1U);
        s_log_valid_cnt++;
    }
    return err;
}

static void syslog_writer_task(void *arg)
{
    (void)arg;
    (void)esp_task_wdt_add(NULL);
    syslog_queue_item_t item;

    for (;;) {
        if (xQueueReceive(s_log_queue, &item, pdMS_TO_TICKS(500)) == pdTRUE) {
            s_log_writer_busy = true;
            if (xSemaphoreTake(s_flash_mutex, portMAX_DELAY) == pdTRUE) {
                (void)syslog_write_one_locked(&item);
                for (uint32_t i = 1; i < SYSLOG_BATCH_MAX; i++) {
                    if (xQueueReceive(s_log_queue, &item, 0) != pdTRUE) {
                        break;
                    }
                    (void)syslog_write_one_locked(&item);
                }
                xSemaphoreGive(s_flash_mutex);
            }
            s_log_writer_busy = false;
        }
        (void)esp_task_wdt_reset();
    }
}

esp_err_t edge_syslog_write(gw_log_level_t level, const char *msg)
{
    if (!msg || !s_log_part || !s_log_queue) return ESP_ERR_INVALID_STATE;

    syslog_queue_item_t item;
    item.level        = level;
    item.timestamp_ms = (uint32_t)(esp_timer_get_time() / 1000ULL);
    strncpy(item.msg, msg, sizeof(item.msg) - 1);
    item.msg[sizeof(item.msg) - 1] = '\0';

    if (xQueueSend(s_log_queue, &item, 0) != pdTRUE) {
        s_log_drop_cnt++;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t edge_syslog_flush(uint32_t timeout_ms)
{
    if (!s_log_part || !s_log_queue || !s_flash_mutex) {
        return ESP_ERR_INVALID_STATE;
    }

    if (!s_log_task) {
        /* Host test environment without background FreeRTOS scheduler: drain directly */
        xSemaphoreTake(s_flash_mutex, portMAX_DELAY);
        syslog_queue_item_t item;
        esp_err_t err = ESP_OK;
        while (xQueueReceive(s_log_queue, &item, 0) == pdTRUE) {
            esp_err_t werr = syslog_write_one_locked(&item);
            if (werr != ESP_OK && err == ESP_OK) {
                err = werr;
            }
        }
        xSemaphoreGive(s_flash_mutex);
        return err;
    }

    int64_t start_us   = esp_timer_get_time();
    int64_t timeout_us = (int64_t)timeout_ms * 1000LL;
    while (uxQueueMessagesWaiting(s_log_queue) > 0 || s_log_writer_busy) {
        if ((esp_timer_get_time() - start_us) >= timeout_us) {
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return ESP_OK;
}

uint32_t edge_syslog_drop_count(void)
{
    return s_log_drop_cnt;
}

esp_err_t edge_syslog_writef(gw_log_level_t level, const char *fmt, ...)
{
    if (!fmt) return ESP_ERR_INVALID_ARG;
    char buf[56];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    return edge_syslog_write(level, buf);
}

uint32_t edge_syslog_count(void)
{
    if (!s_flash_mutex) return 0;
    xSemaphoreTake(s_flash_mutex, portMAX_DELAY);
    uint32_t cnt = s_log_valid_cnt;
    xSemaphoreGive(s_flash_mutex);
    return cnt;
}

size_t edge_syslog_read_reverse(uint32_t skip_newest,
                                edge_syslog_record_t *out_records,
                                size_t max_count)
{
    if (!out_records || max_count == 0 || !s_log_part || !s_flash_mutex) {
        return 0;
    }

    xSemaphoreTake(s_flash_mutex, portMAX_DELAY);

    uint32_t total_slots = s_log_part->size / SYSLOG_ENTRY_SIZE;
    uint32_t max_steps   = s_log_wrapped ? total_slots : (s_log_write_off / SYSLOG_ENTRY_SIZE);
    if (max_steps == 0 || skip_newest >= max_steps) {
        xSemaphoreGive(s_flash_mutex);
        return 0;
    }

    size_t   out_idx      = 0;
    uint32_t skipped      = 0;
    uint32_t off          = s_log_write_off;
    bool     has_prev_seq = false;
    uint32_t prev_seq     = 0;

    for (uint32_t step = 0; step < max_steps && out_idx < max_count; step++) {
        if (off == 0) {
            if (!s_log_wrapped) {
                break;
            }
            off = s_log_part->size - SYSLOG_ENTRY_SIZE;
        } else {
            off -= SYSLOG_ENTRY_SIZE;
        }

        syslog_entry_t raw;
        if (esp_partition_read(s_log_part, off, &raw, sizeof(raw)) != ESP_OK) {
            break;
        }
        if (raw.magic != SYSLOG_MAGIC_V2 || raw.seq_id == 0 || raw.seq_id == 0xFFFFFFFFU) {
            break;
        }
        if (has_prev_seq && raw.seq_id >= prev_seq) {
            break;
        }
        prev_seq     = raw.seq_id;
        has_prev_seq = true;

        if (skipped < skip_newest) {
            skipped++;
            continue;
        }

        out_records[out_idx].level        = (gw_log_level_t)raw.level;
        out_records[out_idx].timestamp_ms = raw.timestamp_ms;
        strncpy(out_records[out_idx].msg, raw.msg, sizeof(out_records[out_idx].msg) - 1);
        out_records[out_idx].msg[sizeof(out_records[out_idx].msg) - 1] = '\0';
        out_idx++;
    }

    xSemaphoreGive(s_flash_mutex);
    return out_idx;
}

static void fill_default_config(gateway_config_t *cfg)
{
    cfg->poll_interval_ms = GW_CFG_POLL_INTERVAL_DEFAULT_MS;
    cfg->relay_state      = false;
}

esp_err_t edge_config_load(gateway_config_t *out_cfg)
{
    if (!out_cfg) {
        return ESP_ERR_INVALID_ARG;
    }
    fill_default_config(out_cfg);

    if (!s_cfg_mutex) {
        return ESP_ERR_INVALID_STATE;
    }

    xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
    nvs_handle_t h = 0;
    esp_err_t err = nvs_open(NVS_NS_CFG, NVS_READONLY, &h);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        xSemaphoreGive(s_cfg_mutex);
        ESP_LOGI(TAG, "NVS config not found, using defaults (poll=%lums, relay=0)",
                 (unsigned long)out_cfg->poll_interval_ms);
        return ESP_OK;
    }
    if (err != ESP_OK) {
        xSemaphoreGive(s_cfg_mutex);
        return err;
    }

    uint32_t poll_ms = 0;
    if (nvs_get_u32(h, NVS_KEY_POLL_MS, &poll_ms) == ESP_OK &&
        poll_ms >= GW_CFG_POLL_INTERVAL_MIN_MS &&
        poll_ms <= GW_CFG_POLL_INTERVAL_MAX_MS) {
        out_cfg->poll_interval_ms = poll_ms;
    }

    uint8_t relay = 0;
    if (nvs_get_u8(h, NVS_KEY_RELAY, &relay) == ESP_OK) {
        out_cfg->relay_state = (relay != 0);
    }

    nvs_close(h);
    xSemaphoreGive(s_cfg_mutex);

    ESP_LOGI(TAG, "Loaded NVS config: poll=%lums, relay=%d",
             (unsigned long)out_cfg->poll_interval_ms, out_cfg->relay_state ? 1 : 0);
    return ESP_OK;
}

esp_err_t edge_config_save(const gateway_config_t *cfg)
{
    if (!cfg ||
        cfg->poll_interval_ms < GW_CFG_POLL_INTERVAL_MIN_MS ||
        cfg->poll_interval_ms > GW_CFG_POLL_INTERVAL_MAX_MS) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_cfg_mutex) {
        return ESP_ERR_INVALID_STATE;
    }

    xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
    nvs_handle_t h = 0;
    esp_err_t err = nvs_open(NVS_NS_CFG, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        xSemaphoreGive(s_cfg_mutex);
        return err;
    }

    bool dirty = false;
    uint32_t cur_poll = 0;
    if (nvs_get_u32(h, NVS_KEY_POLL_MS, &cur_poll) != ESP_OK || cur_poll != cfg->poll_interval_ms) {
        err = nvs_set_u32(h, NVS_KEY_POLL_MS, cfg->poll_interval_ms);
        if (err != ESP_OK) {
            nvs_close(h);
            xSemaphoreGive(s_cfg_mutex);
            return err;
        }
        dirty = true;
    }

    uint8_t cur_relay = 0xFF;
    uint8_t new_relay = cfg->relay_state ? 1 : 0;
    if (nvs_get_u8(h, NVS_KEY_RELAY, &cur_relay) != ESP_OK || cur_relay != new_relay) {
        err = nvs_set_u8(h, NVS_KEY_RELAY, new_relay);
        if (err != ESP_OK) {
            nvs_close(h);
            xSemaphoreGive(s_cfg_mutex);
            return err;
        }
        dirty = true;
    }

    if (dirty) {
        err = nvs_commit(h);
    }

    nvs_close(h);
    xSemaphoreGive(s_cfg_mutex);
    return err;
}

esp_err_t edge_config_reset(gateway_config_t *out_defaults)
{
    if (out_defaults) {
        fill_default_config(out_defaults);
    }
    if (!s_cfg_mutex) {
        return ESP_ERR_INVALID_STATE;
    }

    xSemaphoreTake(s_cfg_mutex, portMAX_DELAY);
    nvs_handle_t h = 0;
    esp_err_t err = nvs_open(NVS_NS_CFG, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_erase_all(h);
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    xSemaphoreGive(s_cfg_mutex);
    return err;
}

uint32_t edge_syslog_get_task_stack_hwm_bytes(void)
{
#ifdef ESP_PLATFORM
    if (!s_log_task) {
        return 0;
    }
    return (uint32_t)(uxTaskGetStackHighWaterMark(s_log_task) * sizeof(StackType_t));
#else
    return 0;
#endif
}
