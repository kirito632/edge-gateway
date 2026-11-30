#include "edge_storage.h"
#include "esp_partition.h"
#include "esp_rom_crc.h"
#include "esp_timer.h"
#include "esp_log.h"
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
static uint32_t s_cache_total_pushed  = 0;
static uint32_t s_cache_total_drained = 0;
static uint32_t s_cache_corrupt_cnt   = 0;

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

static void scan_cache_partition(void)
{
    uint8_t *sector_buf = malloc(FLASH_SECTOR_SIZE);
    if (!sector_buf) {
        ESP_LOGE(TAG, "Failed to allocate scan buffer for cache partition");
        return;
    }

    bool     has_any       = false;
    uint32_t max_seq       = 0;
    uint32_t max_seq_off   = 0;

    bool     has_valid     = false;
    uint32_t min_valid_seq = 0;
    uint32_t min_valid_off = 0;
    uint32_t pending_count = 0;

    /* Full-partition scan guarantees deterministic head/tail recovery after wrap-around */
    for (uint32_t sec = 0; sec < s_cache_part->size; sec += FLASH_SECTOR_SIZE) {
        if (esp_partition_read(s_cache_part, sec, sector_buf, FLASH_SECTOR_SIZE) != ESP_OK) {
            break;
        }
        for (uint32_t pos = 0; pos < FLASH_SECTOR_SIZE; pos += CACHE_ENTRY_SIZE) {
            uint32_t off = sec + pos;
            const cache_entry_t *entry = (const cache_entry_t *)(sector_buf + pos);
            bool is_valid = (entry->magic == CACHE_MAGIC_VALID);
            bool is_sent  = (entry->magic == CACHE_MAGIC_SENT);
            if ((!is_valid && !is_sent) || entry->seq_id == 0 || entry->seq_id == 0xFFFFFFFFU) {
                continue;
            }
            if (!has_any || entry->seq_id > max_seq) {
                max_seq     = entry->seq_id;
                max_seq_off = off;
                has_any     = true;
            }
            if (is_valid) {
                bool len_ok = (entry->data_len > 0U && entry->data_len < sizeof(entry->payload));
                bool crc_ok = len_ok &&
                              (esp_rom_crc32_le(0, (const uint8_t *)entry->payload, entry->data_len) == entry->crc32);
                if (!crc_ok) {
                    /* Corrupt committed slot: ignore for pending count; peek will bit-clear if reached */
                    continue;
                }
                if (!has_valid || entry->seq_id < min_valid_seq) {
                    min_valid_seq = entry->seq_id;
                    min_valid_off = off;
                    has_valid     = true;
                }
                pending_count++;
            }
        }
    }

    free(sector_buf);

    if (!has_any) {
        s_cache_write_off   = 0;
        s_cache_read_off    = 0;
        s_cache_pending_cnt = 0;
        s_cache_next_seq    = 1;
        return;
    }

    s_cache_write_off   = (max_seq_off + CACHE_ENTRY_SIZE) % s_cache_part->size;
    s_cache_next_seq    = (max_seq >= 0xFFFFFFFEU) ? 1U : (max_seq + 1U);
    s_cache_pending_cnt = pending_count;

    /* Check entire slot for 0xFF so half-written uncommitted slots (magic==0xFFFFFFFF) are skipped */
    if ((s_cache_write_off % FLASH_SECTOR_SIZE) != 0) {
        uint8_t next_slot[CACHE_ENTRY_SIZE];
        if (esp_partition_read(s_cache_part, s_cache_write_off, next_slot, sizeof(next_slot)) == ESP_OK &&
            !slot_is_all_ff(next_slot, sizeof(next_slot))) {
            s_cache_write_off = (((s_cache_write_off / FLASH_SECTOR_SIZE) + 1U) * FLASH_SECTOR_SIZE) %
                                s_cache_part->size;
        }
    }

    s_cache_read_off = has_valid ? min_valid_off : s_cache_write_off;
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

esp_err_t edge_cache_push(const char *json, size_t len)
{
    if (!json || len == 0 || len >= sizeof(((cache_entry_t *)0)->payload)) {
        return ESP_ERR_INVALID_ARG;
    }

    xSemaphoreTake(s_flash_mutex, portMAX_DELAY);

    if (s_cache_write_off + CACHE_ENTRY_SIZE > s_cache_part->size) {
        s_cache_write_off = 0;
    }

    bool was_empty = (s_cache_pending_cnt == 0);

    if ((s_cache_write_off % FLASH_SECTOR_SIZE) != 0) {
        uint8_t cur_slot[CACHE_ENTRY_SIZE];
        if (esp_partition_read(s_cache_part, s_cache_write_off, cur_slot, sizeof(cur_slot)) == ESP_OK &&
            !slot_is_all_ff(cur_slot, sizeof(cur_slot))) {
            s_cache_write_off = (((s_cache_write_off / FLASH_SECTOR_SIZE) + 1U) * FLASH_SECTOR_SIZE) %
                                s_cache_part->size;
        }
    }

    if ((s_cache_write_off % FLASH_SECTOR_SIZE) == 0) {
        /* If overwriting unread data in this sector, advance read pointer past this sector */
        if (!was_empty &&
            s_cache_read_off >= s_cache_write_off &&
            s_cache_read_off < s_cache_write_off + FLASH_SECTOR_SIZE) {
            uint32_t dropped = (s_cache_write_off + FLASH_SECTOR_SIZE - s_cache_read_off) / CACHE_ENTRY_SIZE;
            s_cache_pending_cnt = (s_cache_pending_cnt > dropped) ? (s_cache_pending_cnt - dropped) : 0;
            s_cache_read_off = s_cache_write_off + FLASH_SECTOR_SIZE;
            if (s_cache_read_off >= s_cache_part->size) {
                s_cache_read_off = 0;
            }
        }
        esp_err_t err = esp_partition_erase_range(s_cache_part, s_cache_write_off, FLASH_SECTOR_SIZE);
        if (err != ESP_OK) {
            xSemaphoreGive(s_flash_mutex);
            return err;
        }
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
    esp_err_t err = esp_partition_write(s_cache_part,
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
