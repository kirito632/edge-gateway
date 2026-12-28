#include "storage_internal.h"
#include "esp_partition.h"
#include "esp_rom_crc.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "edge_storage";

/* Separate NVS namespace so factory_reset ("gw_cfg") never resets monotonic boot_id */
#define NVS_NS_SYS      "gw_sys"
#define NVS_KEY_BOOT_ID "boot_id"

static const esp_partition_t *s_cache_part  = NULL;
static const esp_partition_t *s_log_part    = NULL;
static SemaphoreHandle_t      s_cache_mutex = NULL;
static SemaphoreHandle_t      s_syslog_mutex = NULL;

static uint32_t         s_cache_write_off     = 0;
static uint32_t         s_cache_read_off      = 0;
static _Atomic uint32_t s_cache_pending_cnt   = 0;
static uint32_t         s_cache_next_seq      = 1;
static _Atomic uint32_t s_cache_total_pushed  = 0;
static _Atomic uint32_t s_cache_total_drained = 0;
static _Atomic uint32_t s_cache_corrupt_cnt   = 0;
static _Atomic bool     s_cache_v3_active     = false;
static uint32_t         s_cache_last_scan_bytes = 0;
static uint32_t         s_cache_last_scan_us    = 0;

static uint32_t s_boot_id = 0;
static bool     s_ota_pending_verify = false;

/* Tracks sectors whose slot 0 was a corrupt VALID record skipped at boot without
 * writing SENT (to preserve the single-SENT-head recovery invariant). Prevents
 * double-decrementing s_cache_pending_cnt when runtime peek later invalidates it. */
#define CACHE_MAX_TRACKED_SECTORS 512U
static uint32_t s_boot_corrupt_head_bitmap[CACHE_MAX_TRACKED_SECTORS / 32U];

static void boot_corrupt_head_clear_all(void)
{
    memset(s_boot_corrupt_head_bitmap, 0, sizeof(s_boot_corrupt_head_bitmap));
}

static void boot_corrupt_head_set(uint32_t sec_idx)
{
    if (sec_idx < CACHE_MAX_TRACKED_SECTORS) {
        s_boot_corrupt_head_bitmap[sec_idx >> 5] |= (1U << (sec_idx & 31U));
    }
}

static void boot_corrupt_head_clear(uint32_t sec_idx)
{
    if (sec_idx < CACHE_MAX_TRACKED_SECTORS) {
        s_boot_corrupt_head_bitmap[sec_idx >> 5] &= ~(1U << (sec_idx & 31U));
    }
}

static bool boot_corrupt_head_take(uint32_t off)
{
    if ((off % FLASH_SECTOR_SIZE) != 0U) {
        return false;
    }
    uint32_t sec_idx = off / FLASH_SECTOR_SIZE;
    if (sec_idx >= CACHE_MAX_TRACKED_SECTORS) {
        return false;
    }
    uint32_t mask = (1U << (sec_idx & 31U));
    bool was_set = (s_boot_corrupt_head_bitmap[sec_idx >> 5] & mask) != 0U;
    s_boot_corrupt_head_bitmap[sec_idx >> 5] &= ~mask;
    return was_set;
}

static void invalidate_corrupt_cache_slot(uint32_t slot_off, bool v3_mode);

SemaphoreHandle_t edge_storage_get_cache_mutex(void)
{
    return s_cache_mutex;
}

SemaphoreHandle_t edge_storage_get_syslog_mutex(void)
{
    return s_syslog_mutex;
}

const esp_partition_t *edge_storage_get_log_part(void)
{
    return s_log_part;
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

void edge_storage_set_ota_pending_verify(bool pending)
{
    if (s_cache_mutex) {
        xSemaphoreTake(s_cache_mutex, portMAX_DELAY);
        s_ota_pending_verify = pending;
        xSemaphoreGive(s_cache_mutex);
    } else {
        s_ota_pending_verify = pending;
    }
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

        bool is_valid = edge_cache_is_magic_valid(magic);
        bool is_sent  = edge_cache_is_magic_sent(magic);
        if ((!is_valid && !is_sent) || seq_id == 0 || seq_id == 0xFFFFFFFFU) {
            continue;
        }
        if (!res->has_any || edge_seq_is_newer(seq_id, res->max_seq)) {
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
                crc_ok = (edge_cache_v3_crc(e3) == e3->crc32);
            }
            if (!crc_ok) {
                if (pos > 0U) {
                    /* Safe to mark non-head corrupt slots SENT at boot (zero erase, does not
                     * alter slot 0 magic) so runtime peek skips them without double-decrement. */
                    invalidate_corrupt_cache_slot(off, (magic == CACHE_V3_MAGIC_VALID));
                } else {
                    /* Do not flip slot 0 to SENT at boot (preserves single SENT-head invariant);
                     * record in bitmap so runtime invalidation does not double-decrement pending. */
                    boot_corrupt_head_set(sec_off / FLASH_SECTOR_SIZE);
                }
                continue;
            }
            if (magic == CACHE_MAGIC_VALID) {
                res->has_v2_valid = true;
            }
            if (!res->has_valid || edge_seq_is_newer(res->min_valid_seq, seq_id)) {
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

    boot_corrupt_head_clear_all();

    uint32_t *sec_seq        = calloc(num_sectors, sizeof(uint32_t));
    uint32_t *sec_magic      = calloc(num_sectors, sizeof(uint32_t));
    bool     *sec_force_fine = calloc(num_sectors, sizeof(bool));
    uint8_t  *sec_buf        = malloc(FLASH_SECTOR_SIZE);
    if (!sec_seq || !sec_magic || !sec_force_fine || !sec_buf) {
        free(sec_seq);
        free(sec_magic);
        free(sec_force_fine);
        free(sec_buf);
        ESP_LOGE(TAG, "Failed to allocate scan buffers for cache partition");
        return;
    }

    bool     has_any       = false;
    uint32_t tail_sec      = 0;
    uint32_t tail_sec_seq  = 0;

    bool     has_valid_hd  = false;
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

        bool is_valid = edge_cache_is_magic_valid(magic);
        bool is_sent  = edge_cache_is_magic_sent(magic);
        if ((!is_valid && !is_sent) || seq_id == 0 || seq_id == 0xFFFFFFFFU) {
            continue;
        }

        /* Only verify CRC on VALID slot 0; never drop the sector on bad CRC because
         * slots 1..N-1 in the same sector may still hold valid unsent records. */
        if (is_valid) {
            bool crc_ok = false;
            if (magic == CACHE_V3_MAGIC_VALID) {
                const cache_entry_v3_t *e3 = (const cache_entry_v3_t *)hdr;
                crc_ok = (edge_cache_v3_crc(e3) == e3->crc32);
            } else if (magic == CACHE_MAGIC_VALID) {
                cache_entry_t e2;
                memcpy(&e2, hdr, sizeof(hdr));
                if (esp_partition_read(s_cache_part,
                                       s * FLASH_SECTOR_SIZE + sizeof(hdr),
                                       ((uint8_t *)&e2) + sizeof(hdr),
                                       sizeof(e2) - sizeof(hdr)) == ESP_OK) {
                    scan_bytes += (uint32_t)(sizeof(e2) - sizeof(hdr));
                    bool len_ok = (e2.data_len > 0U && e2.data_len < sizeof(e2.payload));
                    crc_ok = len_ok &&
                             (esp_rom_crc32_le(0, (const uint8_t *)e2.payload, e2.data_len) == e2.crc32);
                }
            }
            if (!crc_ok) {
                sec_force_fine[s] = true;
            }
        }

        sec_seq[s]   = seq_id;
        sec_magic[s] = magic;

        if (!has_any || edge_seq_is_newer(seq_id, tail_sec_seq)) {
            tail_sec     = s;
            tail_sec_seq = seq_id;
            has_any      = true;
        }
        if (is_valid) {
            if (!has_valid_hd || edge_seq_is_newer(min_valid_seq, seq_id)) {
                min_valid_seq = seq_id;
                has_valid_hd  = true;
            }
        }
    }

    bool pending_verify = s_ota_pending_verify;

    if (!has_any) {
        uint8_t slot0[CACHE_ENTRY_SIZE];
        bool slot0_dirty = false;
        if (esp_partition_read(s_cache_part, 0, slot0, sizeof(slot0)) == ESP_OK) {
            scan_bytes += sizeof(slot0);
            slot0_dirty = !edge_storage_slot_is_all_ff(slot0, sizeof(slot0));
        }
        free(sec_seq);
        free(sec_magic);
        free(sec_force_fine);
        free(sec_buf);

        s_cache_write_off       = slot0_dirty ? (FLASH_SECTOR_SIZE % s_cache_part->size) : 0U;
        s_cache_read_off        = s_cache_write_off;
        atomic_store_explicit(&s_cache_pending_cnt, 0U, memory_order_release);
        s_cache_next_seq        = 1;
        atomic_store_explicit(&s_cache_v3_active, !pending_verify, memory_order_release);
        s_cache_last_scan_bytes = scan_bytes;
        s_cache_last_scan_us    = (uint32_t)(esp_timer_get_time() - t_start);
        return;
    }

    /* Find the latest SENT-head sector before min_valid_sec (the only SENT sector that can be partially acked) */
    bool     has_sent_cand = false;
    uint32_t sent_cand_sec = 0;
    uint32_t sent_cand_seq = 0;
    for (uint32_t s = 0; s < num_sectors; s++) {
        if (sec_seq[s] != 0 && edge_cache_is_magic_sent(sec_magic[s])) {
            if ((!has_valid_hd || edge_seq_is_newer(min_valid_seq, sec_seq[s])) &&
                (!has_sent_cand || edge_seq_is_newer(sec_seq[s], sent_cand_seq))) {
                sent_cand_sec = s;
                sent_cand_seq = sec_seq[s];
                has_sent_cand = true;
            }
        }
    }

    /* Pass 2: Fine-scan tail sector (always) and sent candidate sector (if distinct) */
    uint32_t tail_slot_sz = edge_cache_is_v2_magic(sec_magic[tail_sec]) ? CACHE_ENTRY_SIZE : CACHE_V3_ENTRY_SIZE;
    sector_scan_res_t tail_res = {0};
    if (esp_partition_read(s_cache_part, tail_sec * FLASH_SECTOR_SIZE, sec_buf, FLASH_SECTOR_SIZE) == ESP_OK) {
        scan_bytes += FLASH_SECTOR_SIZE;
        fine_scan_cache_sector(tail_sec * FLASH_SECTOR_SIZE, tail_slot_sz, sec_buf, &tail_res);
    }

    sector_scan_res_t sent_res = {0};
    if (has_sent_cand && sent_cand_sec != tail_sec) {
        uint32_t sent_slot_sz = edge_cache_is_v2_magic(sec_magic[sent_cand_sec]) ? CACHE_ENTRY_SIZE : CACHE_V3_ENTRY_SIZE;
        if (esp_partition_read(s_cache_part, sent_cand_sec * FLASH_SECTOR_SIZE, sec_buf, FLASH_SECTOR_SIZE) == ESP_OK) {
            scan_bytes += FLASH_SECTOR_SIZE;
            fine_scan_cache_sector(sent_cand_sec * FLASH_SECTOR_SIZE, sent_slot_sz, sec_buf, &sent_res);
        }
    }

    /* Aggregate pending count, v2 presence, and oldest valid slot across all sectors */
    uint32_t pending_count    = tail_res.valid_cnt + sent_res.valid_cnt;
    bool     has_v2_valid     = tail_res.has_v2_valid || sent_res.has_v2_valid;
    bool     has_oldest_valid = false;
    uint32_t oldest_valid_seq = 0;
    uint32_t oldest_valid_off = 0;

    if (tail_res.has_valid) {
        has_oldest_valid = true;
        oldest_valid_seq = tail_res.min_valid_seq;
        oldest_valid_off = tail_res.min_valid_off;
    }
    if (sent_res.has_valid &&
        (!has_oldest_valid || edge_seq_is_newer(oldest_valid_seq, sent_res.min_valid_seq))) {
        has_oldest_valid = true;
        oldest_valid_seq = sent_res.min_valid_seq;
        oldest_valid_off = sent_res.min_valid_off;
    }

    for (uint32_t s = 0; s < num_sectors; s++) {
        if (s == tail_sec || (has_sent_cand && s == sent_cand_sec)) {
            continue;
        }
        if (sec_seq[s] == 0 || !edge_cache_is_magic_valid(sec_magic[s])) {
            continue;
        }

        uint32_t sz            = (sec_magic[s] == CACHE_MAGIC_VALID) ? CACHE_ENTRY_SIZE : CACHE_V3_ENTRY_SIZE;
        uint32_t slots_per_sec = FLASH_SECTOR_SIZE / sz;
        bool     full_sec_ok   = false;

        if (!sec_force_fine[s]) {
            uint8_t last_raw[CACHE_ENTRY_SIZE];
            uint32_t last_off = s * FLASH_SECTOR_SIZE + (slots_per_sec - 1U) * sz;
            if (esp_partition_read(s_cache_part, last_off, last_raw, sz) == ESP_OK) {
                scan_bytes += sz;
                uint32_t last_magic = 0;
                uint32_t last_seq   = 0;
                memcpy(&last_magic, last_raw, sizeof(last_magic));
                memcpy(&last_seq, last_raw + 4U, sizeof(last_seq));
                if (last_magic == sec_magic[s] &&
                    edge_seq_diff(last_seq, sec_seq[s]) == (slots_per_sec - 1U)) {
                    if (last_magic == CACHE_V3_MAGIC_VALID) {
                        const cache_entry_v3_t *e3 = (const cache_entry_v3_t *)last_raw;
                        full_sec_ok = (edge_cache_v3_crc(e3) == e3->crc32);
                    } else {
                        const cache_entry_t *e2 = (const cache_entry_t *)last_raw;
                        bool len_ok = (e2->data_len > 0U && e2->data_len < sizeof(e2->payload));
                        full_sec_ok = len_ok &&
                                      (esp_rom_crc32_le(0, (const uint8_t *)e2->payload, e2->data_len) == e2->crc32);
                    }
                }
            }
        }

        if (full_sec_ok) {
            pending_count += slots_per_sec;
            if (sec_magic[s] == CACHE_MAGIC_VALID) {
                has_v2_valid = true;
            }
            if (!has_oldest_valid || edge_seq_is_newer(oldest_valid_seq, sec_seq[s])) {
                has_oldest_valid = true;
                oldest_valid_seq = sec_seq[s];
                oldest_valid_off = s * FLASH_SECTOR_SIZE;
            }
        } else {
            sector_scan_res_t mid_res = {0};
            if (esp_partition_read(s_cache_part, s * FLASH_SECTOR_SIZE, sec_buf, FLASH_SECTOR_SIZE) == ESP_OK) {
                scan_bytes += FLASH_SECTOR_SIZE;
                fine_scan_cache_sector(s * FLASH_SECTOR_SIZE, sz, sec_buf, &mid_res);
            }
            pending_count += mid_res.valid_cnt;
            if (mid_res.has_v2_valid) {
                has_v2_valid = true;
            }
            if (mid_res.has_valid &&
                (!has_oldest_valid || edge_seq_is_newer(oldest_valid_seq, mid_res.min_valid_seq))) {
                has_oldest_valid = true;
                oldest_valid_seq = mid_res.min_valid_seq;
                oldest_valid_off = mid_res.min_valid_off;
            }
        }
    }

    uint32_t read_off = has_oldest_valid ? oldest_valid_off : 0U;

    uint32_t write_off = (tail_res.max_seq_off + tail_slot_sz) % s_cache_part->size;
    uint32_t next_seq  = (tail_res.max_seq >= 0xFFFFFFFEU) ? 1U : (tail_res.max_seq + 1U);

    /* Check entire slot for 0xFF so half-written uncommitted slots (magic==0xFFFFFFFF) are skipped */
    if ((write_off % FLASH_SECTOR_SIZE) != 0) {
        uint8_t next_slot[CACHE_ENTRY_SIZE];
        if (esp_partition_read(s_cache_part, write_off, next_slot, tail_slot_sz) == ESP_OK) {
            scan_bytes += tail_slot_sz;
            if (!edge_storage_slot_is_all_ff(next_slot, tail_slot_sz)) {
                write_off = (((write_off / FLASH_SECTOR_SIZE) + 1U) * FLASH_SECTOR_SIZE) % s_cache_part->size;
            }
        }
    }

    free(sec_seq);
    free(sec_magic);
    free(sec_force_fine);
    free(sec_buf);

    s_cache_write_off   = write_off;
    s_cache_next_seq    = next_seq;
    atomic_store_explicit(&s_cache_pending_cnt, pending_count, memory_order_release);
    s_cache_read_off    = (pending_count > 0) ? read_off : write_off;

    if (pending_count == 0) {
        bool v3_active = !pending_verify;
        atomic_store_explicit(&s_cache_v3_active, v3_active, memory_order_release);
        if (v3_active && tail_slot_sz == CACHE_ENTRY_SIZE &&
            (s_cache_write_off % FLASH_SECTOR_SIZE) != 0) {
            s_cache_write_off = (((s_cache_write_off / FLASH_SECTOR_SIZE) + 1U) * FLASH_SECTOR_SIZE) %
                                s_cache_part->size;
            s_cache_read_off = s_cache_write_off;
        }
    } else {
        atomic_store_explicit(&s_cache_v3_active,
                              (!has_v2_valid && !pending_verify && tail_slot_sz == CACHE_V3_ENTRY_SIZE),
                              memory_order_release);
    }

    s_cache_last_scan_bytes = scan_bytes;
    s_cache_last_scan_us    = (uint32_t)(esp_timer_get_time() - t_start);
}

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

    if (!s_cache_mutex) {
        s_cache_mutex = xSemaphoreCreateMutex();
        if (!s_cache_mutex) {
            return ESP_ERR_NO_MEM;
        }
    }
    if (!s_syslog_mutex) {
        s_syslog_mutex = xSemaphoreCreateMutex();
        if (!s_syslog_mutex) {
            return ESP_ERR_NO_MEM;
        }
    }
    esp_err_t err = edge_config_init_lock();
    if (err != ESP_OK) {
        return err;
    }
    err = edge_syslog_prepare_queue();
    if (err != ESP_OK) {
        return err;
    }

    s_cache_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x80, "cache");
    s_log_part   = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x81, "syslog");
    if (!s_cache_part || !s_log_part) {
        ESP_LOGE(TAG, "Custom Flash partitions (cache/syslog) not found");
        return ESP_ERR_NOT_FOUND;
    }

    init_persistent_boot_id();
    scan_cache_partition();
    err = edge_syslog_start();
    if (err != ESP_OK) {
        return err;
    }

    uint32_t log_w = 0;
    uint32_t log_cnt = 0;
    edge_syslog_get_init_stats(&log_w, &log_cnt);
    ESP_LOGI(TAG, "Storage ready: boot_id=%lu cache(w=%lu, r=%lu, pending=%lu, next_seq=%lu) syslog(w=%lu, cnt=%lu)",
             (unsigned long)s_boot_id,
             (unsigned long)s_cache_write_off, (unsigned long)s_cache_read_off,
             (unsigned long)atomic_load_explicit(&s_cache_pending_cnt, memory_order_relaxed),
             (unsigned long)s_cache_next_seq,
             (unsigned long)log_w, (unsigned long)log_cnt);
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

    uint32_t pending = atomic_load_explicit(&s_cache_pending_cnt, memory_order_relaxed);
    bool was_empty = (pending == 0U);
    *out_was_empty = was_empty;

    if ((s_cache_write_off % FLASH_SECTOR_SIZE) != 0) {
        uint8_t cur_slot[CACHE_ENTRY_SIZE];
        if (esp_partition_read(s_cache_part, s_cache_write_off, cur_slot, slot_size) == ESP_OK &&
            !edge_storage_slot_is_all_ff(cur_slot, slot_size)) {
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
            uint32_t next_pending = (pending > dropped) ? (pending - dropped) : 0U;
            atomic_store_explicit(&s_cache_pending_cnt, next_pending, memory_order_release);
            s_cache_read_off = s_cache_write_off + FLASH_SECTOR_SIZE;
            if (s_cache_read_off >= s_cache_part->size) {
                s_cache_read_off = 0;
            }
        }
        esp_err_t err = esp_partition_erase_range(s_cache_part, s_cache_write_off, FLASH_SECTOR_SIZE);
        if (err != ESP_OK) {
            return err;
        }
        boot_corrupt_head_clear(s_cache_write_off / FLASH_SECTOR_SIZE);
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
        atomic_fetch_add_explicit(&s_cache_pending_cnt, 1U, memory_order_release);
        atomic_fetch_add_explicit(&s_cache_total_pushed, 1U, memory_order_relaxed);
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
    edge_cache_encode_v3_entry(rec, s_cache_next_seq, &entry);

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
        atomic_fetch_add_explicit(&s_cache_pending_cnt, 1U, memory_order_release);
        atomic_fetch_add_explicit(&s_cache_total_pushed, 1U, memory_order_relaxed);
    }
    return err;
}

esp_err_t edge_cache_push(const char *json, size_t len)
{
    if (!json || len == 0 || len >= sizeof(((cache_entry_t *)0)->payload)) {
        return ESP_ERR_INVALID_ARG;
    }

    xSemaphoreTake(s_cache_mutex, portMAX_DELAY);
    esp_err_t err = cache_push_v2_locked(json, len);
    xSemaphoreGive(s_cache_mutex);
    return err;
}

esp_err_t edge_cache_push_record(const edge_telemetry_record_t *rec)
{
    if (!rec || !s_cache_part || !s_cache_mutex) {
        return ESP_ERR_INVALID_ARG;
    }

    xSemaphoreTake(s_cache_mutex, portMAX_DELAY);

    /* Upgrade to v3 at sector boundary once v2 is drained and firmware is confirmed valid */
    bool v3_active = atomic_load_explicit(&s_cache_v3_active, memory_order_relaxed);
    if (!v3_active &&
        atomic_load_explicit(&s_cache_pending_cnt, memory_order_relaxed) == 0U &&
        !s_ota_pending_verify) {
        if ((s_cache_write_off % FLASH_SECTOR_SIZE) != 0) {
            s_cache_write_off = (((s_cache_write_off / FLASH_SECTOR_SIZE) + 1U) * FLASH_SECTOR_SIZE) %
                                s_cache_part->size;
            s_cache_read_off = s_cache_write_off;
        }
        v3_active = true;
        atomic_store_explicit(&s_cache_v3_active, true, memory_order_release);
    }

    esp_err_t err;
    if (!v3_active) {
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
            xSemaphoreGive(s_cache_mutex);
            return ESP_ERR_INVALID_SIZE;
        }
        err = cache_push_v2_locked(json, (size_t)n);
    } else {
        err = cache_push_v3_locked(rec);
    }

    xSemaphoreGive(s_cache_mutex);
    return err;
}

bool edge_cache_has_data(void)
{
    return atomic_load_explicit(&s_cache_pending_cnt, memory_order_acquire) > 0U;
}

uint32_t edge_cache_pending_count(void)
{
    return atomic_load_explicit(&s_cache_pending_cnt, memory_order_acquire);
}

uint32_t edge_cache_total_pushed(void)
{
    return atomic_load_explicit(&s_cache_total_pushed, memory_order_acquire);
}

uint32_t edge_cache_total_drained(void)
{
    return atomic_load_explicit(&s_cache_total_drained, memory_order_acquire);
}

uint32_t edge_cache_corrupt_count(void)
{
    return atomic_load_explicit(&s_cache_corrupt_cnt, memory_order_acquire);
}

static void invalidate_corrupt_cache_slot(uint32_t slot_off, bool v3_mode)
{
    uint32_t sent_magic = v3_mode ? CACHE_V3_MAGIC_SENT : CACHE_MAGIC_SENT;
    esp_err_t werr = esp_partition_write(s_cache_part, slot_off, &sent_magic, sizeof(sent_magic));
    if (werr != ESP_OK) {
        ESP_LOGE(TAG, "Failed to invalidate corrupt cache slot at off=%lu (%s)",
                 (unsigned long)slot_off, esp_err_to_name(werr));
    }
    atomic_fetch_add_explicit(&s_cache_corrupt_cnt, 1U, memory_order_relaxed);
}

static void decrement_cache_pending_locked(void)
{
    uint32_t cur = atomic_load_explicit(&s_cache_pending_cnt, memory_order_relaxed);
    if (cur > 0U) {
        atomic_store_explicit(&s_cache_pending_cnt, cur - 1U, memory_order_release);
    }
}

esp_err_t edge_cache_peek(char *out_json, size_t max_len, size_t *out_len)
{
    if (!out_json || !out_len) return ESP_ERR_INVALID_ARG;

    xSemaphoreTake(s_cache_mutex, portMAX_DELAY);
    if (atomic_load_explicit(&s_cache_pending_cnt, memory_order_relaxed) == 0U) {
        xSemaphoreGive(s_cache_mutex);
        return ESP_ERR_NOT_FOUND;
    }

    uint32_t max_slots = s_cache_part->size / CACHE_ENTRY_SIZE;
    cache_entry_t entry;

    for (uint32_t step = 0;
         step < max_slots && atomic_load_explicit(&s_cache_pending_cnt, memory_order_relaxed) > 0U;
         step++) {
        esp_err_t err = esp_partition_read(s_cache_part, s_cache_read_off, &entry, sizeof(entry));
        if (err != ESP_OK) {
            xSemaphoreGive(s_cache_mutex);
            return err;
        }

        if (entry.magic == CACHE_MAGIC_SENT) {
            /* Skip already logically-deleted slot without decrementing pending count */
            s_cache_read_off = (s_cache_read_off + CACHE_ENTRY_SIZE) % s_cache_part->size;
            continue;
        }

        if (entry.magic != CACHE_MAGIC_VALID) {
            /* Skip empty/uncommitted tail slots (e.g. after dirty-slot sector jump);
             * they were never counted in s_cache_pending_cnt. */
            s_cache_read_off = (s_cache_read_off + CACHE_ENTRY_SIZE) % s_cache_part->size;
            continue;
        }

        if (entry.data_len == 0 || entry.data_len >= sizeof(entry.payload)) {
            bool was_uncounted = boot_corrupt_head_take(s_cache_read_off);
            invalidate_corrupt_cache_slot(s_cache_read_off, false);
            s_cache_read_off = (s_cache_read_off + CACHE_ENTRY_SIZE) % s_cache_part->size;
            if (!was_uncounted) {
                decrement_cache_pending_locked();
            }
            xSemaphoreGive(s_cache_mutex);
            return ESP_ERR_INVALID_STATE;
        }

        if (entry.data_len >= max_len) {
            xSemaphoreGive(s_cache_mutex);
            return ESP_ERR_INVALID_SIZE;
        }

        uint32_t calc_crc = esp_rom_crc32_le(0, (const uint8_t *)entry.payload, entry.data_len);
        if (calc_crc != entry.crc32) {
            bool was_uncounted = boot_corrupt_head_take(s_cache_read_off);
            invalidate_corrupt_cache_slot(s_cache_read_off, false);
            s_cache_read_off = (s_cache_read_off + CACHE_ENTRY_SIZE) % s_cache_part->size;
            if (!was_uncounted) {
                decrement_cache_pending_locked();
            }
            xSemaphoreGive(s_cache_mutex);
            return ESP_ERR_INVALID_CRC;
        }

        memcpy(out_json, entry.payload, entry.data_len);
        out_json[entry.data_len] = '\0';
        *out_len = entry.data_len;

        xSemaphoreGive(s_cache_mutex);
        return ESP_OK;
    }

    atomic_store_explicit(&s_cache_pending_cnt, 0U, memory_order_release);
    xSemaphoreGive(s_cache_mutex);
    return ESP_ERR_NOT_FOUND;
}

esp_err_t edge_cache_ack(void)
{
    xSemaphoreTake(s_cache_mutex, portMAX_DELAY);
    if (atomic_load_explicit(&s_cache_pending_cnt, memory_order_relaxed) == 0U) {
        xSemaphoreGive(s_cache_mutex);
        return ESP_ERR_NOT_FOUND;
    }

    uint32_t sent_magic = CACHE_MAGIC_SENT;
    esp_err_t err = esp_partition_write(s_cache_part, s_cache_read_off, &sent_magic, sizeof(sent_magic));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "edge_cache_ack write failed at off=%lu (%s)",
                 (unsigned long)s_cache_read_off, esp_err_to_name(err));
    }
    s_cache_read_off = (s_cache_read_off + CACHE_ENTRY_SIZE) % s_cache_part->size;
    decrement_cache_pending_locked();
    atomic_fetch_add_explicit(&s_cache_total_drained, 1U, memory_order_relaxed);

    xSemaphoreGive(s_cache_mutex);
    return err;
}

esp_err_t edge_cache_peek_batch(edge_telemetry_record_t *out_recs, size_t max_count, size_t *out_count)
{
    if (!out_recs || max_count == 0 || !out_count) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_count = 0;

    xSemaphoreTake(s_cache_mutex, portMAX_DELAY);
    if (atomic_load_explicit(&s_cache_pending_cnt, memory_order_relaxed) == 0U) {
        xSemaphoreGive(s_cache_mutex);
        return ESP_ERR_NOT_FOUND;
    }
    if (!atomic_load_explicit(&s_cache_v3_active, memory_order_relaxed)) {
        xSemaphoreGive(s_cache_mutex);
        return ESP_ERR_NOT_SUPPORTED;
    }

    uint32_t max_slots = s_cache_part->size / CACHE_V3_ENTRY_SIZE;
    uint32_t off       = s_cache_read_off;
    size_t   collected = 0;
    cache_entry_v3_t entry;

    for (uint32_t step = 0;
         step < max_slots && collected < max_count &&
         atomic_load_explicit(&s_cache_pending_cnt, memory_order_relaxed) > 0U;
         step++) {
        esp_err_t err = esp_partition_read(s_cache_part, off, &entry, sizeof(entry));
        if (err != ESP_OK) {
            break;
        }
        if (edge_cache_is_magic_sent(entry.magic)) {
            off = (off + CACHE_V3_ENTRY_SIZE) % s_cache_part->size;
            if (collected == 0) {
                s_cache_read_off = off;
            }
            continue;
        }
        if (entry.magic != CACHE_V3_MAGIC_VALID) {
            if (collected == 0) {
                /* Skip empty/uncommitted tail slots without decrementing pending_cnt */
                s_cache_read_off = (off + CACHE_V3_ENTRY_SIZE) % s_cache_part->size;
                off = s_cache_read_off;
                continue;
            }
            break;
        }
        if (edge_cache_v3_crc(&entry) != entry.crc32) {
            if (collected > 0 && (off % FLASH_SECTOR_SIZE) == 0U) {
                /* Never flip a subsequent sector's slot 0 to SENT ahead of unacked records
                 * (prevents creating two SENT-head sectors before PUBACK). */
                break;
            }
            bool was_uncounted = boot_corrupt_head_take(off);
            invalidate_corrupt_cache_slot(off, true);
            if (!was_uncounted) {
                decrement_cache_pending_locked();
            }
            off = (off + CACHE_V3_ENTRY_SIZE) % s_cache_part->size;
            if (collected == 0) {
                s_cache_read_off = off;
            }
            continue;
        }

        edge_cache_decode_v3_entry(&entry, &out_recs[collected]);
        collected++;
        off = (off + CACHE_V3_ENTRY_SIZE) % s_cache_part->size;
    }

    if (collected == 0) {
        atomic_store_explicit(&s_cache_pending_cnt, 0U, memory_order_release);
    }
    *out_count = collected;
    xSemaphoreGive(s_cache_mutex);
    return (collected > 0) ? ESP_OK : ESP_ERR_NOT_FOUND;
}

esp_err_t edge_cache_ack_n(size_t count)
{
    if (count == 0) {
        return ESP_OK;
    }

    xSemaphoreTake(s_cache_mutex, portMAX_DELAY);
    if (atomic_load_explicit(&s_cache_pending_cnt, memory_order_relaxed) == 0U) {
        xSemaphoreGive(s_cache_mutex);
        return ESP_ERR_NOT_FOUND;
    }

    bool     v3_active = atomic_load_explicit(&s_cache_v3_active, memory_order_relaxed);
    uint32_t slot_sz   = v3_active ? CACHE_V3_ENTRY_SIZE : CACHE_ENTRY_SIZE;
    uint32_t sent_val  = v3_active ? CACHE_V3_MAGIC_SENT : CACHE_MAGIC_SENT;
    uint32_t valid_val = v3_active ? CACHE_V3_MAGIC_VALID : CACHE_MAGIC_VALID;
    uint32_t max_slots = s_cache_part->size / slot_sz;

    size_t acked = 0;
    esp_err_t last_err = ESP_OK;

    for (uint32_t step = 0;
         step < max_slots && acked < count &&
         atomic_load_explicit(&s_cache_pending_cnt, memory_order_relaxed) > 0U;
         step++) {
        uint32_t magic = 0;
        esp_err_t rerr = esp_partition_read(s_cache_part, s_cache_read_off, &magic, sizeof(magic));
        if (rerr != ESP_OK) {
            last_err = rerr;
            break;
        }
        if (edge_cache_is_magic_sent(magic)) {
            s_cache_read_off = (s_cache_read_off + slot_sz) % s_cache_part->size;
            continue;
        }
        if (magic != valid_val) {
            /* Skip empty/uncommitted slots without decrementing pending_cnt */
            s_cache_read_off = (s_cache_read_off + slot_sz) % s_cache_part->size;
            continue;
        }

        esp_err_t werr = esp_partition_write(s_cache_part, s_cache_read_off, &sent_val, sizeof(sent_val));
        if (werr != ESP_OK) {
            ESP_LOGE(TAG, "edge_cache_ack_n write failed at off=%lu (%s)",
                     (unsigned long)s_cache_read_off, esp_err_to_name(werr));
            last_err = werr;
        }
        s_cache_read_off = (s_cache_read_off + slot_sz) % s_cache_part->size;
        decrement_cache_pending_locked();
        atomic_fetch_add_explicit(&s_cache_total_drained, 1U, memory_order_relaxed);
        acked++;
    }

    xSemaphoreGive(s_cache_mutex);
    return last_err;
}

bool edge_cache_is_v3_active(void)
{
    return atomic_load_explicit(&s_cache_v3_active, memory_order_acquire);
}

uint32_t edge_cache_last_scan_bytes(void)
{
    return s_cache_last_scan_bytes;
}

uint32_t edge_cache_last_scan_us(void)
{
    return s_cache_last_scan_us;
}
