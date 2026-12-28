#include "storage_internal.h"
#include "esp_log.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "edge_syslog";

#define SYSLOG_QUEUE_DEPTH 32U
#define SYSLOG_BATCH_MAX   8U

typedef struct {
    gw_log_level_t level;
    uint32_t       timestamp_ms;
    char           msg[SYSLOG_ENTRY_SIZE - 12];
} syslog_queue_item_t;

static QueueHandle_t    s_log_queue     = NULL;
static TaskHandle_t     s_log_task      = NULL;
static uint32_t         s_log_write_off = 0;
static _Atomic uint32_t s_log_valid_cnt = 0;
static uint32_t         s_log_next_seq  = 1;
static bool             s_log_wrapped   = false;
static _Atomic uint32_t s_log_drop_cnt  = 0;
static _Atomic uint32_t s_log_inflight  = 0;

static void scan_syslog_partition(void)
{
    const esp_partition_t *log_part = edge_storage_get_log_part();
    uint8_t *sector_buf = malloc(FLASH_SECTOR_SIZE);
    if (!sector_buf) {
        ESP_LOGE(TAG, "Failed to allocate scan buffer for syslog partition");
        return;
    }

    bool     has_any     = false;
    uint32_t max_seq     = 0;
    uint32_t max_seq_off = 0;
    uint32_t valid_cnt   = 0;

    for (uint32_t sec = 0; sec < log_part->size; sec += FLASH_SECTOR_SIZE) {
        if (esp_partition_read(log_part, sec, sector_buf, FLASH_SECTOR_SIZE) != ESP_OK) {
            break;
        }
        for (uint32_t pos = 0; pos < FLASH_SECTOR_SIZE; pos += SYSLOG_ENTRY_SIZE) {
            uint32_t off = sec + pos;
            const syslog_entry_t *entry = (const syslog_entry_t *)(sector_buf + pos);
            if (entry->magic != SYSLOG_MAGIC_V2 || entry->seq_id == 0 || entry->seq_id == 0xFFFFFFFFU) {
                continue;
            }
            valid_cnt++;
            if (!has_any || edge_seq_is_newer(entry->seq_id, max_seq)) {
                max_seq     = entry->seq_id;
                max_seq_off = off;
                has_any     = true;
            }
        }
    }

    if (!has_any) {
        free(sector_buf);
        s_log_write_off = 0;
        atomic_store_explicit(&s_log_valid_cnt, 0U, memory_order_release);
        s_log_next_seq  = 1;
        s_log_wrapped   = false;
        return;
    }

    uint32_t write_off = (max_seq_off + SYSLOG_ENTRY_SIZE) % log_part->size;
    s_log_next_seq = (max_seq >= 0xFFFFFFFEU) ? 1U : (max_seq + 1U);

    if ((write_off % FLASH_SECTOR_SIZE) != 0) {
        uint8_t next_slot[SYSLOG_ENTRY_SIZE];
        if (esp_partition_read(log_part, write_off, next_slot, sizeof(next_slot)) == ESP_OK &&
            !edge_storage_slot_is_all_ff(next_slot, sizeof(next_slot))) {
            write_off = (((write_off / FLASH_SECTOR_SIZE) + 1U) * FLASH_SECTOR_SIZE) %
                        log_part->size;
        }
    }

    bool wrapped = (write_off == 0);
    if (!wrapped) {
        for (uint32_t sec = (write_off / FLASH_SECTOR_SIZE) * FLASH_SECTOR_SIZE;
             sec < log_part->size && !wrapped;
             sec += FLASH_SECTOR_SIZE) {
            if (esp_partition_read(log_part, sec, sector_buf, FLASH_SECTOR_SIZE) != ESP_OK) {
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
    atomic_store_explicit(&s_log_valid_cnt, valid_cnt, memory_order_release);
    s_log_wrapped   = wrapped;
}

static esp_err_t syslog_write_one_locked(const syslog_queue_item_t *item)
{
    const esp_partition_t *log_part = edge_storage_get_log_part();
    if (s_log_write_off + SYSLOG_ENTRY_SIZE > log_part->size) {
        s_log_write_off = 0;
        s_log_wrapped = true;
    }
    if ((s_log_write_off % FLASH_SECTOR_SIZE) == 0) {
        if (s_log_wrapped) {
            uint32_t per_sector = FLASH_SECTOR_SIZE / SYSLOG_ENTRY_SIZE;
            uint32_t cur_valid  = atomic_load_explicit(&s_log_valid_cnt, memory_order_relaxed);
            uint32_t next_valid = (cur_valid > per_sector) ? (cur_valid - per_sector) : 0U;
            atomic_store_explicit(&s_log_valid_cnt, next_valid, memory_order_release);
        }
        esp_err_t err = esp_partition_erase_range(log_part, s_log_write_off, FLASH_SECTOR_SIZE);
        if (err != ESP_OK) {
            return err;
        }
    }

    syslog_entry_t entry;
    memset(&entry, 0xFF, sizeof(entry));
    entry.magic        = SYSLOG_MAGIC_V2;
    entry.level        = (uint8_t)item->level;
    entry.boot_id_lo   = (uint8_t)(edge_storage_get_boot_id() & 0xFFU);
    entry.seq_id       = s_log_next_seq;
    entry.timestamp_ms = item->timestamp_ms;
    strncpy(entry.msg, item->msg, sizeof(entry.msg) - 1);
    entry.msg[sizeof(entry.msg) - 1] = '\0';

    esp_err_t err = esp_partition_write(log_part, s_log_write_off, &entry, sizeof(entry));
    if (err == ESP_OK) {
        s_log_write_off += SYSLOG_ENTRY_SIZE;
        if (s_log_write_off >= log_part->size) {
            s_log_write_off = 0;
            s_log_wrapped = true;
        }
        s_log_next_seq = (s_log_next_seq >= 0xFFFFFFFEU) ? 1U : (s_log_next_seq + 1U);
        atomic_fetch_add_explicit(&s_log_valid_cnt, 1U, memory_order_release);
    }
    return err;
}

static void syslog_writer_task(void *arg)
{
    (void)arg;
    (void)esp_task_wdt_add(NULL);
    SemaphoreHandle_t syslog_mutex = edge_storage_get_syslog_mutex();
    syslog_queue_item_t item;

    for (;;) {
        if (xQueueReceive(s_log_queue, &item, pdMS_TO_TICKS(500)) == pdTRUE) {
            if (xSemaphoreTake(syslog_mutex, portMAX_DELAY) == pdTRUE) {
                (void)syslog_write_one_locked(&item);
                atomic_fetch_sub_explicit(&s_log_inflight, 1U, memory_order_acq_rel);
                for (uint32_t i = 1; i < SYSLOG_BATCH_MAX; i++) {
                    if (xQueueReceive(s_log_queue, &item, 0) != pdTRUE) {
                        break;
                    }
                    (void)syslog_write_one_locked(&item);
                    atomic_fetch_sub_explicit(&s_log_inflight, 1U, memory_order_acq_rel);
                }
                xSemaphoreGive(syslog_mutex);
            } else {
                atomic_fetch_sub_explicit(&s_log_inflight, 1U, memory_order_acq_rel);
            }
        }
        (void)esp_task_wdt_reset();
    }
}

esp_err_t edge_syslog_prepare_queue(void)
{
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
    atomic_store_explicit(&s_log_drop_cnt, 0U, memory_order_relaxed);
    atomic_store_explicit(&s_log_inflight, 0U, memory_order_release);
    return ESP_OK;
}

esp_err_t edge_syslog_start(void)
{
    scan_syslog_partition();

    if (!s_log_task) {
        if (xTaskCreatePinnedToCore(syslog_writer_task, "syslog_wr", 3072, NULL, 2, &s_log_task, 0) != pdPASS) {
            ESP_LOGE(TAG, "Failed to create syslog_wr task");
            return ESP_ERR_NO_MEM;
        }
    }
    return ESP_OK;
}

void edge_syslog_get_init_stats(uint32_t *out_write_off, uint32_t *out_valid_cnt)
{
    if (out_write_off) *out_write_off = s_log_write_off;
    if (out_valid_cnt) *out_valid_cnt = atomic_load_explicit(&s_log_valid_cnt, memory_order_relaxed);
}

uint32_t edge_syslog_inflight_count(void)
{
    return atomic_load_explicit(&s_log_inflight, memory_order_acquire);
}

esp_err_t edge_syslog_write(gw_log_level_t level, const char *msg)
{
    const esp_partition_t *log_part = edge_storage_get_log_part();
    if (!msg || !log_part || !s_log_queue) return ESP_ERR_INVALID_STATE;

    syslog_queue_item_t item;
    item.level        = level;
    item.timestamp_ms = (uint32_t)(esp_timer_get_time() / 1000ULL);
    strncpy(item.msg, msg, sizeof(item.msg) - 1);
    item.msg[sizeof(item.msg) - 1] = '\0';

    /* Increment in-flight count BEFORE enqueueing so consumer on the other core can never underflow it */
    atomic_fetch_add_explicit(&s_log_inflight, 1U, memory_order_acq_rel);
    if (xQueueSend(s_log_queue, &item, 0) != pdTRUE) {
        atomic_fetch_sub_explicit(&s_log_inflight, 1U, memory_order_acq_rel);
        atomic_fetch_add_explicit(&s_log_drop_cnt, 1U, memory_order_relaxed);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t edge_syslog_flush(uint32_t timeout_ms)
{
    const esp_partition_t *log_part   = edge_storage_get_log_part();
    SemaphoreHandle_t      syslog_mtx = edge_storage_get_syslog_mutex();
    if (!log_part || !s_log_queue || !syslog_mtx) {
        return ESP_ERR_INVALID_STATE;
    }

    if (!s_log_task) {
        /* Host test environment without background FreeRTOS scheduler: drain directly */
        xSemaphoreTake(syslog_mtx, portMAX_DELAY);
        syslog_queue_item_t item;
        esp_err_t err = ESP_OK;
        while (xQueueReceive(s_log_queue, &item, 0) == pdTRUE) {
            esp_err_t werr = syslog_write_one_locked(&item);
            atomic_fetch_sub_explicit(&s_log_inflight, 1U, memory_order_acq_rel);
            if (werr != ESP_OK && err == ESP_OK) {
                err = werr;
            }
        }
        xSemaphoreGive(syslog_mtx);
        return err;
    }

    int64_t start_us   = esp_timer_get_time();
    int64_t timeout_us = (int64_t)timeout_ms * 1000LL;
    while (atomic_load_explicit(&s_log_inflight, memory_order_acquire) > 0U) {
        if ((esp_timer_get_time() - start_us) >= timeout_us) {
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return ESP_OK;
}

uint32_t edge_syslog_drop_count(void)
{
    return atomic_load_explicit(&s_log_drop_cnt, memory_order_acquire);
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
    if (!edge_storage_get_syslog_mutex()) return 0;
    return atomic_load_explicit(&s_log_valid_cnt, memory_order_acquire);
}

size_t edge_syslog_read_reverse(uint32_t skip_newest,
                                edge_syslog_record_t *out_records,
                                size_t max_count)
{
    const esp_partition_t *log_part   = edge_storage_get_log_part();
    SemaphoreHandle_t      syslog_mtx = edge_storage_get_syslog_mutex();
    if (!out_records || max_count == 0 || !log_part || !syslog_mtx) {
        return 0;
    }

    xSemaphoreTake(syslog_mtx, portMAX_DELAY);

    uint32_t total_slots = log_part->size / SYSLOG_ENTRY_SIZE;
    uint32_t max_steps   = s_log_wrapped ? total_slots : (s_log_write_off / SYSLOG_ENTRY_SIZE);
    if (max_steps == 0 || skip_newest >= max_steps) {
        xSemaphoreGive(syslog_mtx);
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
            off = log_part->size - SYSLOG_ENTRY_SIZE;
        } else {
            off -= SYSLOG_ENTRY_SIZE;
        }

        syslog_entry_t raw;
        if (esp_partition_read(log_part, off, &raw, sizeof(raw)) != ESP_OK) {
            break;
        }
        if (raw.magic != SYSLOG_MAGIC_V2 || raw.seq_id == 0 || raw.seq_id == 0xFFFFFFFFU) {
            break;
        }
        if (has_prev_seq && !edge_seq_is_newer(prev_seq, raw.seq_id)) {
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

    xSemaphoreGive(syslog_mtx);
    return out_idx;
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
