#include "esp_idf_shim.h"
#include "edge_storage.h"
#include "storage_internal.h"
#include "modbus_rtu.h"
#include "net_mqtt_puback_ring.h"
#include "ble_prov_core.h"
#include "prov_txn.h"
#include "cmd_auth.h"
#include "cJSON.h"
#include "mbedtls/md.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int s_failures = 0;

#define ASSERT_TRUE(cond, msg)                                                     \
    do {                                                                           \
        if (!(cond)) {                                                             \
            fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));      \
            s_failures++;                                                          \
            return;                                                                \
        }                                                                          \
    } while (0)

#define ASSERT_EQ_U32(actual, expected, msg)                                       \
    do {                                                                           \
        uint32_t _a = (uint32_t)(actual);                                          \
        uint32_t _e = (uint32_t)(expected);                                        \
        if (_a != _e) {                                                            \
            fprintf(stderr, "FAIL [%s:%d]: %s (got=%lu, expected=%lu)\n",          \
                    __FILE__, __LINE__, (msg), (unsigned long)_a, (unsigned long)_e); \
            s_failures++;                                                          \
            return;                                                                \
        }                                                                          \
    } while (0)

#define ASSERT_EQ_ERR(actual, expected, msg)                                       \
    do {                                                                           \
        esp_err_t _a = (actual);                                                   \
        esp_err_t _e = (expected);                                                 \
        if (_a != _e) {                                                            \
            fprintf(stderr, "FAIL [%s:%d]: %s (got=%d, expected=%d)\n",            \
                    __FILE__, __LINE__, (msg), (int)_a, (int)_e);                  \
            s_failures++;                                                          \
            return;                                                                \
        }                                                                          \
    } while (0)

static uint16_t ref_modbus_crc16_bitwise(const uint8_t *data, size_t len)
{
    uint16_t crc = 0xFFFFU;
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint16_t)data[i];
        for (int b = 0; b < 8; b++) {
            if (crc & 0x0001U) {
                crc = (uint16_t)((crc >> 1) ^ 0xA001U);
            } else {
                crc >>= 1;
            }
        }
    }
    return crc;
}

static void test_cache_basic_and_nor_bitclear(void)
{
    shim_reset_all();
    ASSERT_EQ_ERR(edge_storage_init(), ESP_OK, "init");
    ASSERT_EQ_U32(edge_storage_get_boot_id(), 1U, "first boot_id");
    ASSERT_TRUE(!edge_cache_has_data(), "cache initially empty");

    const char *p1 = "{\"seq\":1,\"t\":25.0}";
    const char *p2 = "{\"seq\":2,\"t\":26.0}";
    ASSERT_EQ_ERR(edge_cache_push(p1, strlen(p1)), ESP_OK, "push 1");
    ASSERT_EQ_ERR(edge_cache_push(p2, strlen(p2)), ESP_OK, "push 2");
    ASSERT_EQ_U32(edge_cache_pending_count(), 2U, "pending == 2");

    char buf[128];
    size_t out_len = 0;
    ASSERT_EQ_ERR(edge_cache_peek(buf, sizeof(buf), &out_len), ESP_OK, "peek 1");
    ASSERT_TRUE(strcmp(buf, p1) == 0, "peek 1 matches p1");

    ASSERT_EQ_ERR(edge_cache_ack(), ESP_OK, "ack 1");
    ASSERT_EQ_U32(edge_cache_pending_count(), 1U, "pending == 1");

    /* Verify slot 0 magic became CACHE_MAGIC_SENT (0x5A5AA500) via 1->0 bitclear */
    const uint8_t *mem = shim_get_cache_mem();
    uint32_t slot0_magic = (uint32_t)mem[0] | ((uint32_t)mem[1] << 8) |
                           ((uint32_t)mem[2] << 16) | ((uint32_t)mem[3] << 24);
    ASSERT_EQ_U32(slot0_magic, 0x5A5AA500U, "slot 0 magic cleared to SENT");

    ASSERT_EQ_ERR(edge_cache_peek(buf, sizeof(buf), &out_len), ESP_OK, "peek 2");
    ASSERT_TRUE(strcmp(buf, p2) == 0, "peek 2 matches p2");
    ASSERT_EQ_ERR(edge_cache_ack(), ESP_OK, "ack 2");
    ASSERT_TRUE(!edge_cache_has_data(), "cache empty after acking all");
    ASSERT_EQ_ERR(edge_cache_peek(buf, sizeof(buf), &out_len), ESP_ERR_NOT_FOUND, "peek empty");
    ASSERT_EQ_U32(shim_nor_illegal_write_count(), 0U, "zero illegal NOR 0->1 writes");
}

static void test_cache_wraparound_and_cold_boot_recovery(void)
{
    shim_reset_all();
    ASSERT_EQ_ERR(edge_storage_init(), ESP_OK, "init");

    const uint32_t total_slots = SHIM_CACHE_SIZE / 128U; /* 8192 */
    const uint32_t per_sector  = SHIM_SECTOR_SIZE / 128U; /* 32 */
    char payload[96];

    /* Push 8250 records (wraps past slot 0 and overwrites first 2 sectors) */
    const uint32_t push_cnt = total_slots + 58U;
    for (uint32_t i = 1; i <= push_cnt; i++) {
        int n = snprintf(payload, sizeof(payload), "{\"seq\":%lu}", (unsigned long)i);
        ASSERT_TRUE(n > 0 && (size_t)n < sizeof(payload), "snprintf");
        ASSERT_EQ_ERR(edge_cache_push(payload, (size_t)n), ESP_OK, "push wrap");
    }

    /* Ack 10 oldest records before reboot */
    for (uint32_t i = 0; i < 10U; i++) {
        size_t len = 0;
        ASSERT_EQ_ERR(edge_cache_peek(payload, sizeof(payload), &len), ESP_OK, "pre-boot peek");
        ASSERT_EQ_ERR(edge_cache_ack(), ESP_OK, "pre-boot ack");
    }

    uint32_t expected_pending = edge_cache_pending_count();
    ASSERT_EQ_U32(expected_pending, push_cnt - (2U * per_sector) - 10U,
                  "pending matches wraparound sector overwrite minus acked");

    /* Simulate cold boot: re-scan Flash & increment boot_id */
    ASSERT_EQ_ERR(edge_storage_init(), ESP_OK, "cold boot re-init");
    ASSERT_EQ_U32(edge_storage_get_boot_id(), 2U, "boot_id incremented to 2");
    ASSERT_EQ_U32(edge_cache_pending_count(), expected_pending, "pending preserved across boot");

    /* First valid seq after 2 overwritten sectors (64 slots) + 10 acked = seq 75 */
    uint32_t expected_first_seq = (2U * per_sector) + 10U + 1U;
    for (uint32_t i = 0; i < expected_pending; i++) {
        size_t len = 0;
        ASSERT_EQ_ERR(edge_cache_peek(payload, sizeof(payload), &len), ESP_OK, "post-boot peek");
        char expected_json[96];
        snprintf(expected_json, sizeof(expected_json), "{\"seq\":%lu}",
                 (unsigned long)(expected_first_seq + i));
        ASSERT_TRUE(strcmp(payload, expected_json) == 0, "FIFO order preserved after wrap+boot");
        ASSERT_EQ_ERR(edge_cache_ack(), ESP_OK, "post-boot ack");
    }

    ASSERT_EQ_U32(edge_cache_pending_count(), 0U, "all drained");
    ASSERT_EQ_U32(shim_nor_illegal_write_count(), 0U, "zero illegal NOR 0->1 writes");
}

static void test_cache_exact_full_ring_cold_boot(void)
{
    shim_reset_all();
    ASSERT_EQ_ERR(edge_storage_init(), ESP_OK, "init");

    const uint32_t total_slots = SHIM_CACHE_SIZE / 128U;
    char payload[64];
    for (uint32_t i = 1; i <= total_slots; i++) {
        int n = snprintf(payload, sizeof(payload), "{\"i\":%lu}", (unsigned long)i);
        ASSERT_EQ_ERR(edge_cache_push(payload, (size_t)n), ESP_OK, "push full");
    }

    ASSERT_EQ_ERR(edge_storage_init(), ESP_OK, "re-init on exact full ring");
    ASSERT_TRUE(edge_cache_has_data(), "exact full ring not treated as empty");
    ASSERT_EQ_U32(edge_cache_pending_count(), total_slots, "pending == total_slots");

    size_t len = 0;
    ASSERT_EQ_ERR(edge_cache_peek(payload, sizeof(payload), &len), ESP_OK, "peek oldest");
    ASSERT_TRUE(strcmp(payload, "{\"i\":1}") == 0, "oldest is seq 1");
    ASSERT_EQ_U32(shim_nor_illegal_write_count(), 0U, "zero illegal NOR writes");
}

static void test_nvs_wear_protection_and_factory_reset(void)
{
    shim_reset_all();
    ASSERT_EQ_ERR(edge_storage_init(), ESP_OK, "init");
    uint32_t commits_after_init = shim_nvs_commit_count();

    gateway_config_t cfg = {
        .poll_interval_ms = 2000U,
        .relay_state      = true,
    };
    ASSERT_EQ_ERR(edge_config_save(&cfg), ESP_OK, "save new config");
    ASSERT_EQ_U32(shim_nvs_commit_count(), commits_after_init + 1U, "committed on change");

    /* Saving identical values must not trigger another nvs_commit() */
    ASSERT_EQ_ERR(edge_config_save(&cfg), ESP_OK, "save identical config");
    ASSERT_EQ_U32(shim_nvs_commit_count(), commits_after_init + 1U, "no commit when unchanged");

    gateway_config_t defaults = {0};
    ASSERT_EQ_ERR(edge_config_reset(&defaults), ESP_OK, "factory reset");
    ASSERT_EQ_U32(defaults.poll_interval_ms, GW_CFG_POLL_INTERVAL_DEFAULT_MS, "default poll_ms");
    ASSERT_TRUE(!defaults.relay_state, "default relay false");
    ASSERT_EQ_U32(edge_storage_get_boot_id(), 1U, "boot_id preserved across factory reset");
}

static void test_modbus_crc16_vectors(void)
{
    /* Standard Modbus RTU Read Holding Registers request: addr=1, func=3, reg=0, cnt=2 */
    const uint8_t req1[] = {0x01, 0x03, 0x00, 0x00, 0x00, 0x02};
    uint16_t crc1 = modbus_crc16(req1, sizeof(req1));
    ASSERT_EQ_U32(crc1, 0x0BC4U, "standard Modbus 0x03 CRC16");
    ASSERT_EQ_U32(crc1, ref_modbus_crc16_bitwise(req1, sizeof(req1)), "matches bitwise ref");

    /* Standard Modbus RTU Read Holding Registers request: addr=1, func=3, reg=1, cnt=2 */
    const uint8_t req_known[] = {0x01, 0x03, 0x00, 0x01, 0x00, 0x02};
    uint16_t crc_known = modbus_crc16(req_known, sizeof(req_known));
    ASSERT_EQ_U32(crc_known & 0xFFU, 0x95U, "known vector CRC lo");
    ASSERT_EQ_U32((crc_known >> 8) & 0xFFU, 0xCBU, "known vector CRC hi");

    /* Standard Modbus RTU Write Single Register: addr=1, func=6, reg=1, val=1 */
    const uint8_t req2[] = {0x01, 0x06, 0x00, 0x01, 0x00, 0x01};
    uint16_t crc2 = modbus_crc16(req2, sizeof(req2));
    ASSERT_EQ_U32(crc2, ref_modbus_crc16_bitwise(req2, sizeof(req2)), "0x06 matches bitwise ref");

    /* Empty & 1-byte edge cases */
    ASSERT_EQ_U32(modbus_crc16(req1, 0), 0xFFFFU, "zero-length CRC16");
    const uint8_t one = 0xAA;
    ASSERT_EQ_U32(modbus_crc16(&one, 1), ref_modbus_crc16_bitwise(&one, 1), "1-byte CRC16");
}

static void test_cache_two_phase_power_loss_all_offsets(void)
{
    /* Fault-inject partial writes across every byte offset 1..127 of a 128B slot */
    for (uint32_t cut = 1; cut < 128U; cut++) {
        shim_reset_all();
        ASSERT_EQ_ERR(edge_storage_init(), ESP_OK, "init for power-loss cut");
        const char *committed = "{\"seq\":1,\"ok\":1}";
        ASSERT_EQ_ERR(edge_cache_push(committed, strlen(committed)), ESP_OK, "push committed");
        ASSERT_EQ_ERR(edge_cache_push("{\"seq\":2,\"ok\":1}", 16U), ESP_OK, "push committed 2");
        char peek_buf[128];
        size_t peek_len = 0;
        ASSERT_EQ_ERR(edge_cache_peek(peek_buf, sizeof(peek_buf), &peek_len), ESP_OK, "peek 1");
        ASSERT_EQ_ERR(edge_cache_ack(), ESP_OK, "ack 1");

        /* Simulate phase-1/phase-2 power loss at slot offset 256 (byte cut out of 128) */
        uint8_t *mem = shim_get_cache_mem();
        for (uint32_t b = 4U; b < cut; b++) {
            mem[256U + b] = (uint8_t)(0x55U ^ (b & 0xFFU));
        }
        if (cut > 124U) {
            /* Partial magic commit (only low bytes cleared, not full 0x5A5AA5A6) */
            mem[256U] = 0xA6U;
        }

        /* Cold boot must keep seq 2, never resend seq 1, and skip dirty slot 256 */
        ASSERT_EQ_ERR(edge_storage_init(), ESP_OK, "cold boot after cut");
        ASSERT_EQ_U32(edge_cache_pending_count(), 1U, "only seq 2 pending");
        ASSERT_EQ_ERR(edge_cache_peek(peek_buf, sizeof(peek_buf), &peek_len), ESP_OK, "peek seq 2");
        ASSERT_TRUE(strcmp(peek_buf, "{\"seq\":2,\"ok\":1}") == 0, "seq 2 intact");
        ASSERT_EQ_ERR(edge_cache_push("{\"seq\":3,\"ok\":1}", 16U), ESP_OK, "push after dirty slot");
        ASSERT_EQ_U32(shim_nor_illegal_write_count(), 0U, "zero illegal NOR writes after dirty skip");
    }

    /* Corrupt slot invalidation: peek bit-clears to SENT so reboot does not recount */
    shim_reset_all();
    ASSERT_EQ_ERR(edge_storage_init(), ESP_OK, "init corrupt test");
    ASSERT_EQ_ERR(edge_cache_push("{\"bad\":1}", 9U), ESP_OK, "push bad");
    ASSERT_EQ_ERR(edge_cache_push("{\"good\":1}", 10U), ESP_OK, "push good");
    uint8_t *mem = shim_get_cache_mem();
    mem[20] ^= 0x01U; /* Flip 1 bit in payload of slot 0 (1->0 or 0->1 in RAM) */

    char buf[128];
    size_t len = 0;
    ASSERT_EQ_ERR(edge_cache_peek(buf, sizeof(buf), &len), ESP_ERR_INVALID_CRC, "detect corrupt CRC");
    ASSERT_EQ_U32(edge_cache_corrupt_count(), 1U, "corrupt count == 1");
    ASSERT_EQ_U32(edge_cache_pending_count(), 1U, "pending == 1");

    ASSERT_EQ_ERR(edge_storage_init(), ESP_OK, "cold boot after corrupt invalidation");
    ASSERT_EQ_U32(edge_cache_pending_count(), 1U, "corrupt slot not recounted on reboot");
    ASSERT_EQ_ERR(edge_cache_peek(buf, sizeof(buf), &len), ESP_OK, "peek surviving good");
    ASSERT_TRUE(strcmp(buf, "{\"good\":1}") == 0, "good record intact");
    ASSERT_EQ_U32(shim_nor_illegal_write_count(), 0U, "zero illegal NOR writes");
}

static void test_syslog_v2_sector_boundary_wrap_and_reverse_read(void)
{
    /* 1. Legacy v1 (0xA55A) entry ignored on cold boot */
    shim_reset_all();
    uint8_t *log_mem = shim_get_syslog_mem();
    log_mem[0] = 0x5AU;
    log_mem[1] = 0xA5U;
    ASSERT_EQ_ERR(edge_storage_init(), ESP_OK, "init with legacy v1 syslog");
    ASSERT_EQ_U32(edge_syslog_count(), 0U, "legacy v1 ignored");

    /* 2. Underfilled ring + cold boot + reverse read */
    for (uint32_t i = 1; i <= 10U; i++) {
        ASSERT_EQ_ERR(edge_syslog_writef(GW_LOG_INFO, "msg-%lu", (unsigned long)i), ESP_OK, "syslog write");
    }
    ASSERT_EQ_ERR(edge_syslog_flush(1000U), ESP_OK, "flush underfilled syslog");
    ASSERT_EQ_ERR(edge_storage_init(), ESP_OK, "reboot underfilled syslog");
    ASSERT_EQ_U32(edge_syslog_count(), 10U, "underfilled count == 10");

    edge_syslog_record_t recs[5];
    size_t n = edge_syslog_read_reverse(0U, recs, 5U);
    ASSERT_EQ_U32((uint32_t)n, 5U, "read 5 newest");
    ASSERT_TRUE(strcmp(recs[0].msg, "msg-10") == 0, "newest is msg-10");
    ASSERT_TRUE(strcmp(recs[4].msg, "msg-6") == 0, "5th newest is msg-6");

    /* 3. Full ring wrap stopping EXACTLY on a sector boundary (zero 0xFFFF slots anywhere) */
    shim_reset_all();
    ASSERT_EQ_ERR(edge_storage_init(), ESP_OK, "init full-wrap syslog");
    const uint32_t total_slots = SHIM_SYSLOG_SIZE / 64U;      /* 16384 */
    const uint32_t per_sector  = SHIM_SECTOR_SIZE / 64U;      /* 64 */
    const uint32_t write_total = total_slots + (per_sector * 3U); /* wraps & stops at sector 3 boundary */
    for (uint32_t i = 1; i <= write_total; i++) {
        ASSERT_EQ_ERR(edge_syslog_writef(GW_LOG_WARN, "wrap-%lu", (unsigned long)i), ESP_OK, "syslog wrap");
        if ((i % 16U) == 0U || i == write_total) {
            ASSERT_EQ_ERR(edge_syslog_flush(1000U), ESP_OK, "syslog wrap flush");
        }
    }

    /* Reboot twice to verify pointer & sequence continuity across multiple boots */
    ASSERT_EQ_ERR(edge_storage_init(), ESP_OK, "reboot 1 at sector boundary");
    ASSERT_EQ_U32(edge_syslog_count(), total_slots, "full ring count == total_slots");
    n = edge_syslog_read_reverse(0U, recs, 2U);
    ASSERT_EQ_U32((uint32_t)n, 2U, "read 2 newest after sector-boundary reboot");
    char expected[32];
    snprintf(expected, sizeof(expected), "wrap-%lu", (unsigned long)write_total);
    ASSERT_TRUE(strcmp(recs[0].msg, expected) == 0, "newest preserved at sector boundary");

    /* Paginated reverse read across sector boundary */
    n = edge_syslog_read_reverse(per_sector - 1U, recs, 3U);
    ASSERT_EQ_U32((uint32_t)n, 3U, "paginated read across sector boundary");
    snprintf(expected, sizeof(expected), "wrap-%lu", (unsigned long)(write_total - (per_sector - 1U)));
    ASSERT_TRUE(strcmp(recs[0].msg, expected) == 0, "paginated offset matches");

    ASSERT_EQ_ERR(edge_syslog_write(GW_LOG_ERROR, "post-boot-log"), ESP_OK, "write after boundary reboot");
    ASSERT_EQ_ERR(edge_syslog_flush(1000U), ESP_OK, "flush post-boot-log");
    ASSERT_EQ_ERR(edge_storage_init(), ESP_OK, "reboot 2");
    n = edge_syslog_read_reverse(0U, recs, 1U);
    ASSERT_EQ_U32((uint32_t)n, 1U, "read post-boot newest");
    ASSERT_TRUE(strcmp(recs[0].msg, "post-boot-log") == 0, "post-boot log at head");
    ASSERT_EQ_U32(shim_nor_illegal_write_count(), 0U, "zero illegal NOR writes in syslog");
}

static void test_async_syslog_queue_drop_and_flush(void)
{
    shim_reset_all();
    ASSERT_EQ_ERR(edge_storage_init(), ESP_OK, "init async syslog test");

    /* Fill bounded queue (depth 32) without flushing */
    for (uint32_t i = 1; i <= 32U; i++) {
        ASSERT_EQ_ERR(edge_syslog_writef(GW_LOG_INFO, "q-%lu", (unsigned long)i), ESP_OK, "queue fill");
    }
    ASSERT_EQ_U32(edge_syslog_count(), 0U, "not yet flushed to flash");
    ASSERT_EQ_U32(edge_syslog_drop_count(), 0U, "zero drops when queue not full");

    /* Overflow by 5 entries -> non-blocking drop + counter */
    for (uint32_t i = 0; i < 5U; i++) {
        ASSERT_EQ_ERR(edge_syslog_write(GW_LOG_WARN, "overflow"), ESP_ERR_NO_MEM, "queue full drop");
    }
    ASSERT_EQ_U32(edge_syslog_drop_count(), 5U, "drop count == 5");

    /* Flush writes all 32 queued entries to Flash */
    ASSERT_EQ_ERR(edge_syslog_flush(1000U), ESP_OK, "flush full queue");
    ASSERT_EQ_U32(edge_syslog_count(), 32U, "32 entries flushed");

    edge_syslog_record_t newest;
    ASSERT_EQ_U32((uint32_t)edge_syslog_read_reverse(0U, &newest, 1U), 1U, "read newest flushed");
    ASSERT_TRUE(strcmp(newest.msg, "q-32") == 0, "newest is q-32");
}

static void test_cache_v3_compact_capacity_and_batch_fifo(void)
{
    shim_reset_all();
    ASSERT_EQ_ERR(edge_storage_init(), ESP_OK, "init v3 test");
    ASSERT_TRUE(edge_cache_is_v3_active(), "v3 active on clean valid boot");
    /* Empty partition sector-header scan reads 256*32 + 128 = 8320 bytes (vs 1MB full scan) */
    ASSERT_TRUE(edge_cache_last_scan_bytes() <= 16384U, "empty cold-boot scan <= 16KB");

    /* Push 300 records: 32B/slot -> 128/sector -> only 3 sector erases (v2 would take 10 erases) */
    for (uint32_t i = 1; i <= 300U; i++) {
        edge_telemetry_record_t rec = {
            .boot_id      = 7U,
            .seq          = i,
            .timestamp_ms = 1000U + i * 100U,
            .temperature  = 24.5f + (float)(i % 10U) * 0.1f,
            .humidity     = 55.0f,
            .light_lux    = (float)(500U + i),
            .relay_state  = (i % 2U) == 0U,
            .quality_mask = (uint8_t)(i & 0x03U),
        };
        ASSERT_EQ_ERR(edge_cache_push_record(&rec), ESP_OK, "push v3 record");
    }
    ASSERT_EQ_U32(edge_cache_pending_count(), 300U, "300 v3 records pending");
    ASSERT_EQ_U32(shim_flash_erase_count(), 3U, "300 v3 records need only 3 sector erases");

    /* Batch peek 16 & ack 16 */
    edge_telemetry_record_t batch[16];
    size_t got = 0;
    ASSERT_EQ_ERR(edge_cache_peek_batch(batch, 16U, &got), ESP_OK, "peek batch 16");
    ASSERT_EQ_U32((uint32_t)got, 16U, "got 16 records");
    for (size_t i = 0; i < got; i++) {
        ASSERT_EQ_U32(batch[i].seq, (uint32_t)(i + 1U), "batch FIFO seq");
        ASSERT_EQ_U32(batch[i].quality_mask, (uint32_t)((i + 1U) & 0x03U), "quality_mask preserved");
    }
    ASSERT_EQ_ERR(edge_cache_ack_n(16U), ESP_OK, "ack 16");
    ASSERT_EQ_U32(edge_cache_pending_count(), 284U, "284 remaining after ack 16");

    /* Cold boot recovery via sector-header index scan */
    ASSERT_EQ_ERR(edge_storage_init(), ESP_OK, "reboot v3");
    ASSERT_TRUE(edge_cache_is_v3_active(), "v3 remains active");
    ASSERT_EQ_U32(edge_cache_pending_count(), 284U, "284 pending after reboot");
    ASSERT_TRUE(edge_cache_last_scan_bytes() <= 20480U, "sector-header scan reads <= 20KB");

    ASSERT_EQ_ERR(edge_cache_peek_batch(batch, 4U, &got), ESP_OK, "peek after reboot");
    ASSERT_EQ_U32((uint32_t)got, 4U, "got 4 after reboot");
    ASSERT_EQ_U32(batch[0].seq, 17U, "first after reboot is seq 17");
    ASSERT_EQ_U32(shim_nor_illegal_write_count(), 0U, "zero illegal NOR writes in v3");
}

static void test_cache_v2_to_v3_upgrade_and_pending_verify_guard(void)
{
    shim_reset_all();
    ASSERT_EQ_ERR(edge_storage_init(), ESP_OK, "init v2->v3 test");
    ASSERT_EQ_ERR(edge_cache_push("{\"seq\":1}", 9U), ESP_OK, "push legacy v2 #1");
    ASSERT_EQ_ERR(edge_cache_push("{\"seq\":2}", 9U), ESP_OK, "push legacy v2 #2");

    /* Simulate OTA reboot into PENDING_VERIFY with un-drained v2 records */
    edge_storage_set_ota_pending_verify(true);
    ASSERT_EQ_ERR(edge_storage_init(), ESP_OK, "reboot into PENDING_VERIFY with v2");
    ASSERT_TRUE(!edge_cache_is_v3_active(), "v2 compat active while v2 pending + PENDING_VERIFY");
    ASSERT_EQ_U32(edge_cache_pending_count(), 2U, "2 v2 pending");

    /* Structured push while in v2 compat writes v2 JSON */
    edge_telemetry_record_t r3 = {
        .boot_id = 2U, .seq = 3U, .timestamp_ms = 3000U,
        .temperature = 26.0f, .humidity = 50.0f, .light_lux = 400.0f,
        .relay_state = true, .quality_mask = 0x03U,
    };
    ASSERT_EQ_ERR(edge_cache_push_record(&r3), ESP_OK, "push_record in v2 compat");
    ASSERT_EQ_U32(edge_cache_pending_count(), 3U, "3 v2 pending");

    /* Drain all 3 v2 records */
    char jbuf[128];
    size_t jlen = 0;
    for (int i = 0; i < 3; i++) {
        ASSERT_EQ_ERR(edge_cache_peek(jbuf, sizeof(jbuf), &jlen), ESP_OK, "peek v2");
        ASSERT_EQ_ERR(edge_cache_ack(), ESP_OK, "ack v2");
    }
    ASSERT_EQ_U32(edge_cache_pending_count(), 0U, "v2 drained");

    /* Still PENDING_VERIFY -> must NOT switch to v3 yet */
    edge_telemetry_record_t r4 = {
        .boot_id = 2U, .seq = 4U, .timestamp_ms = 4000U,
        .temperature = 27.0f, .humidity = 51.0f, .light_lux = 450.0f,
        .relay_state = false, .quality_mask = 0x01U,
    };
    ASSERT_EQ_ERR(edge_cache_push_record(&r4), ESP_OK, "push_record still PENDING_VERIFY");
    ASSERT_TRUE(!edge_cache_is_v3_active(), "stays v2 during PENDING_VERIFY");
    ASSERT_EQ_ERR(edge_cache_peek(jbuf, sizeof(jbuf), &jlen), ESP_OK, "peek v2 r4");
    ASSERT_EQ_ERR(edge_cache_ack(), ESP_OK, "ack v2 r4");

    /* Confirm OTA valid -> next push_record switches cleanly at sector boundary to v3 */
    edge_storage_set_ota_pending_verify(false);
    edge_telemetry_record_t r5 = {
        .boot_id = 2U, .seq = 5U, .timestamp_ms = 5000U,
        .temperature = 28.0f, .humidity = 52.0f, .light_lux = 500.0f,
        .relay_state = true, .quality_mask = 0x03U,
    };
    ASSERT_EQ_ERR(edge_cache_push_record(&r5), ESP_OK, "push_record after confirm valid");
    ASSERT_TRUE(edge_cache_is_v3_active(), "switched to v3 after drain + confirm valid");

    edge_telemetry_record_t out5;
    size_t cnt = 0;
    ASSERT_EQ_ERR(edge_cache_peek_batch(&out5, 1U, &cnt), ESP_OK, "peek_batch v3 r5");
    ASSERT_EQ_U32((uint32_t)cnt, 1U, "got 1 v3 record");
    ASSERT_EQ_U32(out5.seq, 5U, "r5 seq matches");
    ASSERT_EQ_U32(out5.quality_mask, 0x03U, "r5 quality_mask matches");
    ASSERT_EQ_U32(shim_nor_illegal_write_count(), 0U, "zero illegal NOR writes on v2->v3");
}

static void test_cache_partial_ack_then_wraparound_power_loss(void)
{
    shim_reset_all();
    ASSERT_EQ_ERR(edge_storage_init(), ESP_OK, "init partial ack wrap");

    const uint32_t total_slots = SHIM_CACHE_SIZE / 128U; /* 8192 */
    const uint32_t per_sector  = SHIM_SECTOR_SIZE / 128U; /* 32 */
    char payload[64];

    for (uint32_t i = 1; i <= 50U; i++) {
        int n = snprintf(payload, sizeof(payload), "{\"seq\":%lu}", (unsigned long)i);
        ASSERT_EQ_ERR(edge_cache_push(payload, (size_t)n), ESP_OK, "push 1..50");
    }
    for (uint32_t i = 0; i < 40U; i++) {
        size_t len = 0;
        ASSERT_EQ_ERR(edge_cache_peek(payload, sizeof(payload), &len), ESP_OK, "peek 1..40");
        ASSERT_EQ_ERR(edge_cache_ack(), ESP_OK, "ack 1..40");
    }

    /* Push up to total_slots + 12 (wraps past slot 0, erases sector 0, writes 8193..8204) */
    const uint32_t final_seq = total_slots + 12U;
    for (uint32_t i = 51U; i <= final_seq; i++) {
        int n = snprintf(payload, sizeof(payload), "{\"seq\":%lu}", (unsigned long)i);
        ASSERT_EQ_ERR(edge_cache_push(payload, (size_t)n), ESP_OK, "push wrap after partial ack");
    }

    /* Cold boot: sector 0 (32 slots) overwritten, sector 1 slots 33..40 remain SENT; oldest unread = 41 */
    ASSERT_EQ_ERR(edge_storage_init(), ESP_OK, "cold boot after partial ack + wrap");
    ASSERT_EQ_U32(edge_cache_pending_count(), final_seq - per_sector - 8U, "pending after partial ack + wrap");

    size_t len = 0;
    ASSERT_EQ_ERR(edge_cache_peek(payload, sizeof(payload), &len), ESP_OK, "peek oldest unread");
    ASSERT_TRUE(strcmp(payload, "{\"seq\":41}") == 0, "oldest unread is seq 41");
    ASSERT_EQ_U32(shim_nor_illegal_write_count(), 0U, "zero illegal NOR writes");
}

static void test_modbus_read_registers_frames(void)
{
    shim_reset_all();
    ASSERT_EQ_ERR(modbus_rtu_init(1, 17, 18, 9600), ESP_OK, "modbus_rtu_init");

    /* 1. Valid 2-register response: addr=1, func=3, bytes=4, regs=[250, 560] */
    uint8_t valid_rx[9] = {0x01, 0x03, 0x04, 0x00, 0xFA, 0x02, 0x30, 0x00, 0x00};
    uint16_t crc = modbus_crc16(valid_rx, 7);
    valid_rx[7] = (uint8_t)(crc & 0xFFU);
    valid_rx[8] = (uint8_t)((crc >> 8) & 0xFFU);
    shim_uart_set_rx(valid_rx, sizeof(valid_rx));

    uint16_t regs[2] = {0};
    ASSERT_EQ_ERR(modbus_read_registers(0x01, 0x03, 0x0001, 2, regs), ESP_OK, "valid read response");
    ASSERT_EQ_U32(regs[0], 250U, "reg 0 == 250");
    ASSERT_EQ_U32(regs[1], 560U, "reg 1 == 560");

    /* 2. 5-byte exception frame with valid CRC -> ESP_ERR_INVALID_RESPONSE */
    uint8_t exc_rx[5] = {0x01, 0x83, 0x02, 0x00, 0x00};
    crc = modbus_crc16(exc_rx, 3);
    exc_rx[3] = (uint8_t)(crc & 0xFFU);
    exc_rx[4] = (uint8_t)((crc >> 8) & 0xFFU);
    shim_uart_set_rx(exc_rx, sizeof(exc_rx));
    ASSERT_EQ_ERR(modbus_read_registers(0x01, 0x03, 0x0001, 2, regs),
                  ESP_ERR_INVALID_RESPONSE, "5-byte exception frame");

    /* 3. Exception frame with bad CRC -> ESP_ERR_INVALID_CRC */
    uint8_t bad_exc_rx[5] = {0x01, 0x83, 0x02, 0x00, 0x00};
    shim_uart_set_rx(bad_exc_rx, sizeof(bad_exc_rx));
    ASSERT_EQ_ERR(modbus_read_registers(0x01, 0x03, 0x0001, 2, regs),
                  ESP_ERR_INVALID_CRC, "exception frame bad CRC");

    /* 4. Empty RX -> ESP_ERR_TIMEOUT */
    shim_uart_set_rx(NULL, 0);
    ASSERT_EQ_ERR(modbus_read_registers(0x01, 0x03, 0x0001, 2, regs),
                  ESP_ERR_TIMEOUT, "empty RX timeout");
}

static void test_dual_flash_mutex_atomics_and_syslog_flush_boundaries(void)
{
    shim_reset_all();
    ASSERT_EQ_ERR(edge_storage_init(), ESP_OK, "init dual lock test");

    /* 1. Independent cache & syslog mutex handles */
    SemaphoreHandle_t cache_mtx  = edge_storage_get_cache_mutex();
    SemaphoreHandle_t syslog_mtx = edge_storage_get_syslog_mutex();
    ASSERT_TRUE(cache_mtx != NULL, "cache mutex created");
    ASSERT_TRUE(syslog_mtx != NULL, "syslog mutex created");
    ASSERT_TRUE(cache_mtx != syslog_mtx, "cache and syslog mutexes are distinct");

    /* 2. Lock-free atomic stats consistency across v3 push / ack */
    uint32_t pushed_before  = edge_cache_total_pushed();
    uint32_t drained_before = edge_cache_total_drained();
    ASSERT_TRUE(edge_cache_is_v3_active(), "v3 active on clean boot");

    edge_telemetry_record_t rec = {
        .boot_id = 1U, .seq = 1U, .timestamp_ms = 1234U,
        .temperature = 25.5f, .humidity = 50.0f, .light_lux = 300.0f,
        .relay_state = false, .quality_mask = 0x03U,
    };
    ASSERT_EQ_ERR(edge_cache_push_record(&rec), ESP_OK, "push v3 #1");
    rec.seq = 2U;
    ASSERT_EQ_ERR(edge_cache_push_record(&rec), ESP_OK, "push v3 #2");
    ASSERT_EQ_U32(edge_cache_pending_count(), 2U, "atomic pending == 2");
    ASSERT_EQ_U32(edge_cache_total_pushed(), pushed_before + 2U, "atomic total_pushed +2");
    ASSERT_EQ_ERR(edge_cache_ack_n(1U), ESP_OK, "ack 1");
    ASSERT_EQ_U32(edge_cache_pending_count(), 1U, "atomic pending == 1");
    ASSERT_EQ_U32(edge_cache_total_drained(), drained_before + 1U, "atomic total_drained +1");

    /* 3. edge_syslog inflight tracking: enqueue increment, full-queue rollback, flush drain & reboot reset */
    ASSERT_EQ_U32(edge_syslog_inflight_count(), 0U, "initial inflight == 0");
    ASSERT_EQ_ERR(edge_syslog_flush(0U), ESP_OK, "flush empty queue succeeds immediately");

    for (uint32_t i = 0; i < 32U; i++) {
        ASSERT_EQ_ERR(edge_syslog_writef(GW_LOG_INFO, "inf-%lu", (unsigned long)i), ESP_OK, "enqueue 32");
    }
    ASSERT_EQ_U32(edge_syslog_inflight_count(), 32U, "inflight == 32 when queue full");
    ASSERT_EQ_U32(edge_syslog_drop_count(), 0U, "zero drops before overflow");

    /* Overflow attempts must roll back inflight count accurately */
    for (uint32_t i = 0; i < 4U; i++) {
        ASSERT_EQ_ERR(edge_syslog_write(GW_LOG_WARN, "drop-me"), ESP_ERR_NO_MEM, "overflow returns NO_MEM");
    }
    ASSERT_EQ_U32(edge_syslog_inflight_count(), 32U, "inflight rolled back on queue-full");
    ASSERT_EQ_U32(edge_syslog_drop_count(), 4U, "atomic drop count == 4");

    /* Flush drains all 32 entries and zeroes inflight */
    ASSERT_EQ_ERR(edge_syslog_flush(1000U), ESP_OK, "flush 32 queued entries");
    ASSERT_EQ_U32(edge_syslog_inflight_count(), 0U, "inflight == 0 after flush");
    ASSERT_EQ_U32(edge_syslog_count(), 32U, "atomic syslog valid count == 32");

    /* Unflushed queued items across simulated reboot must reset inflight & drop_cnt cleanly */
    ASSERT_EQ_ERR(edge_syslog_write(GW_LOG_INFO, "unflushed-1"), ESP_OK, "enqueue unflushed 1");
    ASSERT_EQ_ERR(edge_syslog_write(GW_LOG_INFO, "unflushed-2"), ESP_OK, "enqueue unflushed 2");
    ASSERT_EQ_U32(edge_syslog_inflight_count(), 2U, "inflight == 2 before reboot");
    ASSERT_EQ_ERR(edge_storage_init(), ESP_OK, "re-init clears stale queue & inflight");
    ASSERT_EQ_U32(edge_syslog_inflight_count(), 0U, "inflight reset to 0 on prepare_queue");
    ASSERT_EQ_U32(edge_syslog_drop_count(), 0U, "drop_cnt reset to 0 on prepare_queue");
    ASSERT_EQ_U32(edge_syslog_count(), 32U, "persisted syslog count preserved across reboot");
}

static void test_net_mqtt_puback_ring_concurrency_and_wrap(void)
{
    net_mqtt_puback_ring_t ring;
    net_mqtt_puback_ring_reset(&ring);

    /* Invalid msg_id <= 0 must be ignored */
    net_mqtt_puback_ring_record(&ring, 0);
    net_mqtt_puback_ring_record(&ring, -5);
    ASSERT_TRUE(!net_mqtt_puback_ring_consume(&ring, 0), "consume(0) returns false");
    ASSERT_TRUE(!net_mqtt_puback_ring_consume(&ring, -5), "consume(-5) returns false");

    /* Interleaved async cmd_ack PUBACKs + sync history PUBACK + late old PUBACK */
    net_mqtt_puback_ring_record(&ring, 101);
    net_mqtt_puback_ring_record(&ring, 200); /* target sync history msg_id */
    net_mqtt_puback_ring_record(&ring, 102);
    net_mqtt_puback_ring_record(&ring, 50);  /* late PUBACK from timed-out publish */
    net_mqtt_puback_ring_record(&ring, 103);

    ASSERT_TRUE(net_mqtt_puback_ring_consume(&ring, 200), "target msg_id 200 not overwritten");
    ASSERT_TRUE(!net_mqtt_puback_ring_consume(&ring, 200), "duplicate consume(200) prevented");
    ASSERT_TRUE(net_mqtt_puback_ring_consume(&ring, 101), "interleaved 101 still present");
    ASSERT_TRUE(net_mqtt_puback_ring_consume(&ring, 50), "late 50 still present");

    /* Full ring wrap-around: write 20 IDs (1..20); slots hold 5..20, 1..4 evicted */
    net_mqtt_puback_ring_reset(&ring);
    for (int id = 1; id <= (int)(NET_MQTT_PUBACK_RING_SIZE + 4U); id++) {
        net_mqtt_puback_ring_record(&ring, id);
    }
    for (int id = 1; id <= 4; id++) {
        ASSERT_TRUE(!net_mqtt_puback_ring_consume(&ring, id), "oldest evicted on wrap");
    }
    for (int id = 5; id <= (int)(NET_MQTT_PUBACK_RING_SIZE + 4U); id++) {
        ASSERT_TRUE(net_mqtt_puback_ring_consume(&ring, id), "newest 16 retained after wrap");
        ASSERT_TRUE(!net_mqtt_puback_ring_consume(&ring, id), "each wrapped id consumed once");
    }

    /* Reset clears all entries */
    net_mqtt_puback_ring_record(&ring, 777);
    net_mqtt_puback_ring_reset(&ring);
    ASSERT_TRUE(!net_mqtt_puback_ring_consume(&ring, 777), "reset clears previous entries");
}

static void test_modbus_offline_backoff_and_recovery(void)
{
    shim_reset_all();
    ASSERT_EQ_ERR(modbus_rtu_init(1, 17, 18, 9600), ESP_OK, "modbus_rtu_init for backoff");
    shim_uart_reset();
    ASSERT_EQ_U32(shim_uart_tx_count(), 0U, "initial uart tx count == 0");

    gateway_telemetry_t tel;
    memset(&tel, 0, sizeof(tel));

    /* 1. Five consecutive timeouts reach offline threshold (err_cnt == 5) for both slaves */
    shim_uart_set_rx(NULL, 0);
    int64_t t_before = esp_timer_get_time();
    for (int i = 0; i < 5; i++) {
        modbus_poll_all(&tel);
    }
    ASSERT_EQ_U32(shim_uart_tx_count(), 10U, "5 cycles * 2 slaves == 10 TX");
    ASSERT_EQ_U32((uint32_t)((esp_timer_get_time() - t_before) / 1000LL), 100U,
                  "5 cycles * 2 slaves * 10ms == 100ms");
    ASSERT_EQ_U32(tel.quality_mask, 0x00U, "both slaves offline after 5 failures");

    /* 2. Next 2 cycles must skip UART TX and skip 10ms inter-frame vTaskDelay */
    t_before = esp_timer_get_time();
    modbus_poll_all(&tel);
    modbus_poll_all(&tel);
    ASSERT_EQ_U32(shim_uart_tx_count(), 10U, "backoff skips UART TX for 2 cycles");
    ASSERT_EQ_U32((uint32_t)((esp_timer_get_time() - t_before) / 1000LL), 0U,
                  "backoff skips trailing 10ms vTaskDelay");

    /* 3. Cycle 8 probes both slaves again; still failing -> exponential backoff increases to 4 */
    t_before = esp_timer_get_time();
    modbus_poll_all(&tel);
    ASSERT_EQ_U32(shim_uart_tx_count(), 12U, "due probe sends 1 TX per slave");
    ASSERT_EQ_U32((uint32_t)((esp_timer_get_time() - t_before) / 1000LL), 20U,
                  "probe runs normal 10ms delay per slave");

    t_before = esp_timer_get_time();
    for (int i = 0; i < 4; i++) {
        modbus_poll_all(&tel);
    }
    ASSERT_EQ_U32(shim_uart_tx_count(), 12U, "exponential backoff skips next 4 cycles");
    ASSERT_EQ_U32((uint32_t)((esp_timer_get_time() - t_before) / 1000LL), 0U,
                  "exponential backoff skips 50ms delay for all 4 cycles");

    /* 4. Next due probe: slave 0x01 responds validly while slave 0x02 stays offline */
    uint8_t valid_rx[9] = {0x01, 0x03, 0x04, 0x00, 0xFA, 0x02, 0x30, 0x00, 0x00};
    uint16_t crc = modbus_crc16(valid_rx, 7);
    valid_rx[7] = (uint8_t)(crc & 0xFFU);
    valid_rx[8] = (uint8_t)((crc >> 8) & 0xFFU);
    shim_uart_set_rx(valid_rx, sizeof(valid_rx));

    modbus_poll_all(&tel);
    ASSERT_EQ_U32(shim_uart_tx_count(), 14U, "probe sends to both slaves");
    ASSERT_EQ_U32(tel.quality_mask, 0x01U, "slave 0x01 recovered online, 0x02 still offline");
    ASSERT_TRUE(tel.temperature > 24.9f && tel.temperature < 25.1f, "slave 0x01 temp decoded");
    ASSERT_TRUE(tel.humidity > 55.9f && tel.humidity < 56.1f, "slave 0x01 humi decoded");

    /* 5. Immediately following cycle polls recovered slave 0x01 only (0x02 backed off for 8 cycles) */
    shim_uart_set_rx(valid_rx, sizeof(valid_rx));
    t_before = esp_timer_get_time();
    modbus_poll_all(&tel);
    ASSERT_EQ_U32(shim_uart_tx_count(), 15U, "only recovered slave 0x01 polled");
    ASSERT_EQ_U32((uint32_t)((esp_timer_get_time() - t_before) / 1000LL), 10U,
                  "only 1 * 10ms delay for online slave");
    ASSERT_EQ_U32(tel.quality_mask, 0x01U, "quality_mask remains 0x01");

    /* 6. Re-initializing modbus_rtu resets online & backoff states cleanly */
    ASSERT_EQ_ERR(modbus_rtu_init(1, 17, 18, 9600), ESP_OK, "re-init resets backoff");
    shim_uart_reset();
    ASSERT_EQ_U32(modbus_get_quality_mask(), 0x00U, "re-init clears quality_mask");
    modbus_poll_all(&tel);
    ASSERT_EQ_U32(shim_uart_tx_count(), 2U, "after re-init both slaves polled immediately");
}

static void test_net_config_atomic_blob_and_isolation(void)
{
    shim_reset_all();
    ASSERT_EQ_ERR(edge_storage_init(), ESP_OK, "init for gw_net tests");

    /* 1. Initial load without gw_net returns ESP_ERR_NOT_FOUND with zeroed struct */
    gateway_net_config_t loaded;
    memset(&loaded, 0xAA, sizeof(loaded));
    ASSERT_EQ_ERR(edge_net_config_load(&loaded), ESP_ERR_NOT_FOUND, "missing gw_net returns NOT_FOUND");
    ASSERT_EQ_U32(loaded.magic, 0U, "missing gw_net zeroes out_cfg");
    ASSERT_EQ_U32(loaded.has_wifi, 0U, "missing gw_net has_wifi == 0");

    /* 2. Save valid gw_net blob and verify roundtrip + wear protection */
    uint32_t commits_before = shim_nvs_commit_count();
    gateway_net_config_t cfg;
    memset(&cfg, 0xCC, sizeof(cfg)); /* dirty padding/trailing bytes must be normalized to 0 */
    cfg.has_wifi = 1U;
    cfg.has_mqtt = 1U;
    strcpy(cfg.wifi_ssid, "Factory-AP-5G");
    strcpy(cfg.wifi_pass, "S3cretP@ssw0rd!");
    strcpy(cfg.mqtt.uri, "mqtts://broker.example.com:8883");
    strcpy(cfg.mqtt.client_id, "gw-node-01");
    cfg.mqtt.username[0] = '\0';
    cfg.mqtt.password[0] = '\0';

    ASSERT_EQ_ERR(edge_net_config_save(&cfg), ESP_OK, "save gw_net blob");
    ASSERT_EQ_U32(shim_nvs_commit_count(), commits_before + 1U, "gw_net save committed once");

    /* Identical logical config with different dirty padding must skip commit */
    memset(&cfg, 0x55, sizeof(cfg));
    cfg.has_wifi = 1U;
    cfg.has_mqtt = 1U;
    strcpy(cfg.wifi_ssid, "Factory-AP-5G");
    strcpy(cfg.wifi_pass, "S3cretP@ssw0rd!");
    strcpy(cfg.mqtt.uri, "mqtts://broker.example.com:8883");
    strcpy(cfg.mqtt.client_id, "gw-node-01");
    cfg.mqtt.username[0] = '\0';
    cfg.mqtt.password[0] = '\0';
    ASSERT_EQ_ERR(edge_net_config_save(&cfg), ESP_OK, "save identical gw_net");
    ASSERT_EQ_U32(shim_nvs_commit_count(), commits_before + 1U, "identical gw_net skips nvs_commit");

    ASSERT_EQ_ERR(edge_net_config_load(&loaded), ESP_OK, "load gw_net blob");
    ASSERT_EQ_U32(loaded.magic, GW_NET_CFG_MAGIC, "magic matches");
    ASSERT_EQ_U32(loaded.version, GW_NET_CFG_VERSION, "version matches");
    ASSERT_EQ_U32(loaded.has_wifi, 1U, "has_wifi == 1");
    ASSERT_EQ_U32(loaded.has_mqtt, 1U, "has_mqtt == 1");
    ASSERT_TRUE(strcmp(loaded.wifi_ssid, "Factory-AP-5G") == 0, "ssid roundtrip");
    ASSERT_TRUE(strcmp(loaded.wifi_pass, "S3cretP@ssw0rd!") == 0, "pass roundtrip");
    ASSERT_TRUE(strcmp(loaded.mqtt.uri, "mqtts://broker.example.com:8883") == 0, "uri roundtrip");
    ASSERT_TRUE(strcmp(loaded.mqtt.client_id, "gw-node-01") == 0, "client_id roundtrip");

    /* 3. factory_reset (edge_config_reset) clears gw_cfg but preserves gw_net and boot_id */
    gateway_config_t app_cfg = { .poll_interval_ms = 5000U, .relay_state = true };
    ASSERT_EQ_ERR(edge_config_save(&app_cfg), ESP_OK, "save gw_cfg");
    gateway_config_t defaults = {0};
    ASSERT_EQ_ERR(edge_config_reset(&defaults), ESP_OK, "factory_reset gw_cfg");
    ASSERT_EQ_U32(defaults.poll_interval_ms, GW_CFG_POLL_INTERVAL_DEFAULT_MS, "gw_cfg reset to default");
    ASSERT_EQ_U32(edge_storage_get_boot_id(), 1U, "boot_id preserved");

    gateway_net_config_t after_factory;
    ASSERT_EQ_ERR(edge_net_config_load(&after_factory), ESP_OK, "gw_net preserved across factory_reset");
    ASSERT_TRUE(strcmp(after_factory.wifi_ssid, "Factory-AP-5G") == 0, "gw_net ssid intact");

    /* 4. Corrupted magic, version, CRC32, and size mismatch all fall back cleanly */
    nvs_handle_t h = 0;
    ASSERT_EQ_ERR(nvs_open("gw_net", NVS_READWRITE, &h), ESP_OK, "open gw_net for fault injection");

    gateway_net_config_t bad = after_factory;
    bad.magic ^= 0x1U;
    ASSERT_EQ_ERR(nvs_set_blob(h, "net_cfg", &bad, sizeof(bad)), ESP_OK, "inject bad magic");
    ASSERT_EQ_ERR(edge_net_config_load(&loaded), ESP_ERR_NOT_FOUND, "bad magic rejected");
    ASSERT_EQ_U32(loaded.magic, 0U, "bad magic zeroes out_cfg");

    bad = after_factory;
    bad.version = GW_NET_CFG_VERSION + 1U;
    ASSERT_EQ_ERR(nvs_set_blob(h, "net_cfg", &bad, sizeof(bad)), ESP_OK, "inject bad version");
    ASSERT_EQ_ERR(edge_net_config_load(&loaded), ESP_ERR_NOT_FOUND, "bad version rejected");

    bad = after_factory;
    bad.crc32 ^= 0x80000000U;
    ASSERT_EQ_ERR(nvs_set_blob(h, "net_cfg", &bad, sizeof(bad)), ESP_OK, "inject bad crc32");
    ASSERT_EQ_ERR(edge_net_config_load(&loaded), ESP_ERR_NOT_FOUND, "bad crc32 rejected");

    uint8_t short_blob[16] = {0};
    ASSERT_EQ_ERR(nvs_set_blob(h, "net_cfg", short_blob, sizeof(short_blob)), ESP_OK, "inject short blob");
    ASSERT_EQ_ERR(edge_net_config_load(&loaded), ESP_ERR_NOT_FOUND, "short blob rejected");
    nvs_close(h);

    /* 5. Restore valid gw_net + gw_cfg, then edge_net_config_reset clears only gw_net */
    ASSERT_EQ_ERR(edge_net_config_save(&cfg), ESP_OK, "restore gw_net");
    ASSERT_EQ_ERR(edge_config_save(&app_cfg), ESP_OK, "restore gw_cfg");

    uint32_t commits_pre_reset = shim_nvs_commit_count();
    ASSERT_EQ_ERR(edge_net_config_reset(), ESP_OK, "reset gw_net");
    ASSERT_EQ_U32(shim_nvs_commit_count(), commits_pre_reset + 1U, "reset gw_net committed");
    ASSERT_EQ_ERR(edge_net_config_load(&loaded), ESP_ERR_NOT_FOUND, "gw_net empty after reset");

    /* Idempotent second reset skips commit */
    ASSERT_EQ_ERR(edge_net_config_reset(), ESP_OK, "second reset gw_net is idempotent");
    ASSERT_EQ_U32(shim_nvs_commit_count(), commits_pre_reset + 1U, "idempotent reset skips commit");

    gateway_config_t app_cfg_after = {0};
    ASSERT_EQ_ERR(edge_config_load(&app_cfg_after), ESP_OK, "gw_cfg intact after net reset");
    ASSERT_EQ_U32(app_cfg_after.poll_interval_ms, 5000U, "gw_cfg poll_ms preserved");
    ASSERT_TRUE(app_cfg_after.relay_state, "gw_cfg relay preserved");
}

static void test_ble_prov_core_json_wpa_uri_mtu_and_sched(void)
{
    ble_prov_req_t req;

    /* 1. Valid full JSON with escaped quotes and backslashes */
    const char *valid_json =
        "{\"wifi\":{\"ssid\":\"Lab\\\"AP\\\\1\",\"pass\":\"P@ss\\\"w0rd123\"},"
        "\"mqtt\":{\"uri\":\"mqtts://broker.example.com:8883\",\"client_id\":\"gw-01\"},"
        "\"force_save\":true}";
    ASSERT_EQ_U32(ble_prov_parse_json(valid_json, strlen(valid_json), true, &req),
                  BLE_PROV_PARSE_OK, "valid escaped JSON parses");
    ASSERT_TRUE(req.has_wifi && req.has_mqtt && req.force_save, "flags parsed");
    ASSERT_TRUE(strcmp(req.ssid, "Lab\"AP\\1") == 0, "escaped ssid unescaped");
    ASSERT_TRUE(strcmp(req.pass, "P@ss\"w0rd123") == 0, "escaped pass unescaped");
    ASSERT_TRUE(strcmp(req.mqtt_uri, "mqtts://broker.example.com:8883") == 0, "uri parsed");
    ASSERT_TRUE(strcmp(req.mqtt_client_id, "gw-01") == 0, "client_id parsed");

    /* 2. Duplicate keys (top-level & nested), unknown keys, non-bool force_save, trailing garbage */
    const char *dup_top = "{\"wifi\":{\"ssid\":\"A\"},\"wifi\":{\"ssid\":\"B\"}}";
    ASSERT_EQ_U32(ble_prov_parse_json(dup_top, strlen(dup_top), false, &req),
                  BLE_PROV_PARSE_INVALID_FIELD, "duplicate top key rejected");

    const char *dup_nested = "{\"wifi\":{\"ssid\":\"A\",\"ssid\":\"B\"}}";
    ASSERT_EQ_U32(ble_prov_parse_json(dup_nested, strlen(dup_nested), false, &req),
                  BLE_PROV_PARSE_INVALID_FIELD, "duplicate nested key rejected");

    const char *unknown_key = "{\"wifi\":{\"ssid\":\"A\"},\"extra\":1}";
    ASSERT_EQ_U32(ble_prov_parse_json(unknown_key, strlen(unknown_key), false, &req),
                  BLE_PROV_PARSE_INVALID_FIELD, "unknown key rejected");

    const char *bad_force = "{\"wifi\":{\"ssid\":\"A\"},\"force_save\":1}";
    ASSERT_EQ_U32(ble_prov_parse_json(bad_force, strlen(bad_force), false, &req),
                  BLE_PROV_PARSE_INVALID_FIELD, "non-bool force_save rejected");

    const char *trailing = "{\"wifi\":{\"ssid\":\"A\"}}garbage";
    ASSERT_EQ_U32(ble_prov_parse_json(trailing, strlen(trailing), false, &req),
                  BLE_PROV_PARSE_INVALID_JSON, "trailing garbage rejected");

    const char *empty_obj = "{}";
    ASSERT_EQ_U32(ble_prov_parse_json(empty_obj, strlen(empty_obj), false, &req),
                  BLE_PROV_PARSE_INVALID_FIELD, "empty object rejected");

    /* 3. SSID UTF-8 byte length (1..32B) and control char rejection */
    ASSERT_TRUE(!ble_prov_validate_ssid(""), "empty ssid rejected");
    ASSERT_TRUE(ble_prov_validate_ssid("12345678901234567890123456789012"), "32B ssid valid");
    ASSERT_TRUE(!ble_prov_validate_ssid("123456789012345678901234567890123"), "33B ssid rejected");
    /* 10 Chinese chars = 30 UTF-8 bytes (valid); 11 Chinese chars = 33 UTF-8 bytes (rejected) */
    const char utf8_30[31] =
        "\xE4\xB8\xAD\xE4\xB8\xAD\xE4\xB8\xAD\xE4\xB8\xAD\xE4\xB8\xAD"
        "\xE4\xB8\xAD\xE4\xB8\xAD\xE4\xB8\xAD\xE4\xB8\xAD\xE4\xB8\xAD";
    const char utf8_33[34] =
        "\xE4\xB8\xAD\xE4\xB8\xAD\xE4\xB8\xAD\xE4\xB8\xAD\xE4\xB8\xAD"
        "\xE4\xB8\xAD\xE4\xB8\xAD\xE4\xB8\xAD\xE4\xB8\xAD\xE4\xB8\xAD\xE4\xB8\xAD";
    ASSERT_TRUE(ble_prov_validate_ssid(utf8_30), "30B UTF-8 ssid valid");
    ASSERT_TRUE(!ble_prov_validate_ssid(utf8_33), "33B UTF-8 ssid rejected");
    ASSERT_TRUE(!ble_prov_validate_ssid("Bad\nSSID"), "control char in ssid rejected");

    /* 4. WPA password rules: empty, 8..63 printable ASCII, or 64 hex */
    ASSERT_TRUE(ble_prov_validate_password(""), "empty password (open AP) valid");
    ASSERT_TRUE(!ble_prov_validate_password("1234567"), "7B password rejected");
    ASSERT_TRUE(ble_prov_validate_password("12345678"), "8B password valid");
    ASSERT_TRUE(ble_prov_validate_password(
        "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcde"), "63B password valid");
    ASSERT_TRUE(ble_prov_validate_password(
        "0123456789abcdef0123456789ABCDEF0123456789abcdef0123456789ABCDEF"), "64B hex PSK valid");
    ASSERT_TRUE(!ble_prov_validate_password(
        "0123456789abcdef0123456789ABCDEF0123456789abcdef0123456789ABCDEG"), "64B non-hex rejected");
    ASSERT_TRUE(!ble_prov_validate_password("bad\x01pass!"), "non-printable char in password rejected");

    /* 5. MQTT URI validation (schemes, port bounds, TLS-only, malformed) */
    ASSERT_TRUE(ble_prov_validate_mqtt_uri("mqtt://broker.emqx.io:1883", false), "mqtt valid");
    ASSERT_TRUE(ble_prov_validate_mqtt_uri("mqtts://broker.emqx.io:8883", true), "mqtts tls_only valid");
    ASSERT_TRUE(ble_prov_validate_mqtt_uri("wss://broker.emqx.io:8084/mqtt", true), "wss tls_only valid");
    ASSERT_TRUE(ble_prov_validate_mqtt_uri("mqtt://[::1]:1883", false), "IPv6 literal valid");
    ASSERT_TRUE(!ble_prov_validate_mqtt_uri("mqtt://broker.emqx.io:1883", true), "mqtt rejected under tls_only");
    ASSERT_TRUE(!ble_prov_validate_mqtt_uri("http://broker.emqx.io:1883", false), "http scheme rejected");
    ASSERT_TRUE(!ble_prov_validate_mqtt_uri("mqtt://:1883", false), "empty host rejected");
    ASSERT_TRUE(!ble_prov_validate_mqtt_uri("mqtt://broker.emqx.io:0", false), "port 0 rejected");
    ASSERT_TRUE(!ble_prov_validate_mqtt_uri("mqtt://broker.emqx.io:65536", false), "port 65536 rejected");
    ASSERT_TRUE(!ble_prov_validate_mqtt_uri("mqtt://user:pass@broker.emqx.io", false), "userinfo rejected");
    ASSERT_TRUE(!ble_prov_validate_mqtt_uri("mqtt://broker emqx.io", false), "whitespace rejected");

    /* 6. MTU payload selection & low-MTU (23B) anti-truncation */
    ble_status_snapshot_t snap = {
        .wifi_connected = true,
        .mqtt_connected = true,
        .relay_state = true,
        .quality_mask = 3U,
        .temperature = 25.4f,
        .humidity = 61.2f,
        .light_lux = 480U,
        .cache_pending = 5U,
        .internal_free_heap = 123456U,
        .ota_state = "valid",
    };
    char out_buf[256];
    size_t out_len = 0U;
    bool degraded = false;
    ASSERT_TRUE(ble_prov_format_status_notify(&snap, 247U, out_buf, sizeof(out_buf), &out_len, &degraded),
                "full status fits MTU 247");
    ASSERT_TRUE(!degraded && out_len <= 240U && out_buf[out_len - 1U] == '}', "full JSON intact");

    ASSERT_TRUE(ble_prov_format_status_notify(&snap, 23U, out_buf, sizeof(out_buf), &out_len, &degraded),
                "low MTU 23 degrades cleanly");
    ASSERT_TRUE(degraded && out_len <= 20U && out_buf[0] == '{' && out_buf[out_len - 1U] == '}',
                "low MTU produces valid <=20B JSON without truncation");
    ASSERT_TRUE(!ble_prov_format_status_notify(&snap, 10U, out_buf, sizeof(out_buf), &out_len, &degraded),
                "impossibly small MTU fails instead of truncating");

    /* 7. Notify coalescing, rate-limiting & critical priority bypass */
    ble_notify_sched_t sched;
    ble_notify_sched_init(&sched, 1000U);
    ASSERT_TRUE(ble_notify_sched_push_periodic(&sched, "P1", 2U), "push P1");
    ASSERT_TRUE(ble_notify_sched_push_periodic(&sched, "P2", 2U), "push P2 overwrites P1");
    ASSERT_EQ_U32(sched.periodic_coalesced, 1U, "P1 coalesced");

    char pop_buf[32];
    size_t pop_len = 0U;
    bool is_crit = false;
    ASSERT_TRUE(ble_notify_sched_pop(&sched, 100U, pop_buf, sizeof(pop_buf), &pop_len, &is_crit), "pop P2");
    ASSERT_TRUE(!is_crit && pop_len == 2U && memcmp(pop_buf, "P2", 2U) == 0, "latest P2 popped");

    /* Rate-limited periodic at t=500ms must wait, but critical event bypasses rate-limit */
    ASSERT_TRUE(ble_notify_sched_push_periodic(&sched, "P3", 2U), "push P3");
    ASSERT_TRUE(!ble_notify_sched_pop(&sched, 500U, pop_buf, sizeof(pop_buf), &pop_len, &is_crit),
                "P3 rate-limited before min_interval_ms");
    ASSERT_TRUE(ble_notify_sched_push_critical(&sched, "C1", 2U), "push C1");
    ASSERT_TRUE(ble_notify_sched_pop(&sched, 500U, pop_buf, sizeof(pop_buf), &pop_len, &is_crit),
                "C1 bypasses rate-limit");
    ASSERT_TRUE(is_crit && memcmp(pop_buf, "C1", 2U) == 0, "C1 popped as critical");

    /* Periodic becomes due at t=1100ms */
    ASSERT_TRUE(ble_notify_sched_pop(&sched, 1100U, pop_buf, sizeof(pop_buf), &pop_len, &is_crit),
                "P3 due at t=1100ms");
    ASSERT_TRUE(!is_crit && memcmp(pop_buf, "P3", 2U) == 0, "P3 popped");

    /* Critical queue overflow preserves queued items and counts drops */
    for (uint32_t i = 0; i < BLE_NOTIFY_CRIT_QUEUE_CAP; i++) {
        ASSERT_TRUE(ble_notify_sched_push_critical(&sched, "CR", 2U), "fill crit queue");
    }
    ASSERT_TRUE(!ble_notify_sched_push_critical(&sched, "OV", 2U), "overflow crit queue returns false");
    ASSERT_EQ_U32(sched.critical_dropped, 1U, "critical_dropped incremented");
}

static void test_prov_txn_state_machine_and_mutex(void)
{
    prov_txn_t txn;
    prov_txn_init(&txn);
    ASSERT_TRUE(!prov_txn_is_active(&txn), "starts IDLE");

    prov_net_snapshot_t old_snap = {
        .has_wifi = true,
        .has_mqtt = true,
        .ssid = "Old-AP",
        .pass = "OldPass123",
        .mqtt_uri = "mqtt://old.broker:1883",
        .mqtt_client_id = "gw-old",
    };
    ble_prov_req_t req = {
        .has_wifi = true,
        .has_mqtt = false,
        .force_save = false,
        .ssid = "New-AP",
        .pass = "NewPass123",
    };
    prov_precond_t pre = {
        .window_type = PROV_WINDOW_REMOTE,
        .ota_pending_verify = true,
        .ota_in_progress = false,
        .sim_offline = false,
    };

    /* 1. Preconditions & window permissions */
    ASSERT_EQ_U32(prov_txn_begin(&txn, &req, &pre, &old_snap, 1000U),
                  PROV_ERR_OTA_PENDING_VERIFY, "rejects OTA_PENDING_VERIFY");
    pre.ota_pending_verify = false;
    pre.ota_in_progress = true;
    ASSERT_EQ_U32(prov_txn_begin(&txn, &req, &pre, &old_snap, 1000U),
                  PROV_ERR_OTA_IN_PROGRESS, "rejects OTA_IN_PROGRESS");
    pre.ota_in_progress = false;
    pre.sim_offline = true;
    ASSERT_EQ_U32(prov_txn_begin(&txn, &req, &pre, &old_snap, 1000U),
                  PROV_ERR_SIM_OFFLINE, "rejects SIM_OFFLINE");
    pre.sim_offline = false;
    pre.window_type = PROV_WINDOW_NONE;
    ASSERT_EQ_U32(prov_txn_begin(&txn, &req, &pre, &old_snap, 1000U),
                  PROV_ERR_WINDOW_REQUIRED, "rejects WINDOW_REQUIRED");

    /* Non-physical window rejects force_save */
    pre.window_type = PROV_WINDOW_REMOTE;
    req.force_save = true;
    ASSERT_EQ_U32(prov_txn_begin(&txn, &req, &pre, &old_snap, 1000U),
                  PROV_ERR_PHYSICAL_WINDOW_REQUIRED, "REMOTE rejects force_save");

    /* Physical window allows force_save -> FORCE_COMMIT -> SAVED_UNVERIFIED */
    pre.window_type = PROV_WINDOW_PHYSICAL;
    ASSERT_EQ_U32(prov_txn_begin(&txn, &req, &pre, &old_snap, 1000U),
                  PROV_ERR_NONE, "PHYSICAL accepts force_save");
    ASSERT_EQ_U32(txn.state, PROV_STATE_FORCE_COMMIT, "enters FORCE_COMMIT");
    ASSERT_TRUE(strcmp(txn.target_cfg.mqtt_uri, "mqtt://old.broker:1883") == 0,
                "partial wifi update preserves old mqtt_uri");
    ASSERT_EQ_U32(prov_txn_on_commit_result(&txn, true),
                  PROV_ACTION_FINISH_OPEN_GATE, "force_save commit finishes");
    ASSERT_EQ_U32(txn.state, PROV_STATE_IDLE, "back to IDLE");
    ASSERT_EQ_U32(txn.last_result, PROV_RESULT_SAVED_UNVERIFIED, "result SAVED_UNVERIFIED");

    /* 2. Normal trial-connect success + PROV_BUSY re-entry guard + stale tx_id isolation */
    req.force_save = false;
    pre.window_type = PROV_WINDOW_REMOTE;
    ASSERT_EQ_U32(prov_txn_begin(&txn, &req, &pre, &old_snap, 2000U), PROV_ERR_NONE, "begin trial");
    ASSERT_EQ_U32(txn.state, PROV_STATE_TRIAL_CONNECTING, "in TRIAL_CONNECTING");
    uint32_t active_tx = txn.tx_id;
    ASSERT_EQ_U32(prov_txn_begin(&txn, &req, &pre, &old_snap, 2100U),
                  PROV_ERR_PROV_BUSY, "concurrent submit returns PROV_BUSY");
    ASSERT_EQ_U32(txn.tx_id, active_tx, "PROV_BUSY does not alter active tx_id");

    prov_link_diag_t stale = {
        .tx_id = active_tx - 1U,
        .got_ip = true, .mqtt_connected = true, .suback_received = true,
    };
    ASSERT_EQ_U32(prov_txn_on_link_update(&txn, &stale, 2200U, 15000U, 10000U),
                  PROV_ACTION_NONE, "stale tx_id ignored");

    prov_link_diag_t ok_diag = {
        .tx_id = active_tx,
        .wifi_associated = true, .got_ip = true, .mqtt_connected = true, .suback_received = true,
    };
    ASSERT_EQ_U32(prov_txn_on_link_update(&txn, &ok_diag, 3000U, 15000U, 10000U),
                  PROV_ACTION_COMMIT_NVS, "trial verified -> COMMIT");
    ASSERT_EQ_U32(txn.state, PROV_STATE_COMMIT, "state COMMIT");
    ASSERT_EQ_U32(prov_txn_on_commit_result(&txn, true),
                  PROV_ACTION_FINISH_OPEN_GATE, "commit ok -> IDLE");
    ASSERT_EQ_U32(txn.last_result, PROV_RESULT_APPLIED, "result APPLIED");

    /* 3. Trial failure -> ROLLBACK -> RECOVERING (recovered=true) */
    ASSERT_EQ_U32(prov_txn_begin(&txn, &req, &pre, &old_snap, 5000U), PROV_ERR_NONE, "begin trial #2");
    prov_link_diag_t auth_fail = { .tx_id = txn.tx_id, .link_err = PROV_ERR_WIFI_AUTH_FAILED };
    ASSERT_EQ_U32(prov_txn_on_link_update(&txn, &auth_fail, 6000U, 15000U, 10000U),
                  PROV_ACTION_START_ROLLBACK, "auth fail -> ROLLBACK");
    ASSERT_EQ_U32(txn.state, PROV_STATE_ROLLBACK, "state ROLLBACK");
    uint32_t pre_rec_tx = txn.tx_id;
    ASSERT_TRUE(prov_txn_start_recovery(&txn, 6100U), "start recovery");
    ASSERT_TRUE(txn.tx_id == pre_rec_tx + 1U && txn.state == PROV_STATE_RECOVERING, "fresh recovery tx_id");

    prov_link_diag_t rec_ok = {
        .tx_id = txn.tx_id, .got_ip = true, .mqtt_connected = true, .suback_received = true,
    };
    ASSERT_EQ_U32(prov_txn_on_link_update(&txn, &rec_ok, 8000U, 15000U, 10000U),
                  PROV_ACTION_FINISH_OPEN_GATE, "recovery succeeded");
    ASSERT_EQ_U32(txn.state, PROV_STATE_IDLE, "back to IDLE after recovery");
    ASSERT_EQ_U32(txn.last_err, PROV_ERR_WIFI_AUTH_FAILED, "original fail_err preserved");
    ASSERT_TRUE(txn.last_recovered && txn.has_recovery_outcome, "recovered=true");

    /* 4. NVS_COMMIT_FAILED triggers ROLLBACK -> RECOVERING timeout (recovered=false) */
    ASSERT_EQ_U32(prov_txn_begin(&txn, &req, &pre, &old_snap, 10000U), PROV_ERR_NONE, "begin trial #3");
    ok_diag.tx_id = txn.tx_id;
    ASSERT_EQ_U32(prov_txn_on_link_update(&txn, &ok_diag, 11000U, 15000U, 10000U),
                  PROV_ACTION_COMMIT_NVS, "verified");
    ASSERT_EQ_U32(prov_txn_on_commit_result(&txn, false),
                  PROV_ACTION_START_ROLLBACK, "NVS commit fail -> ROLLBACK");
    ASSERT_TRUE(prov_txn_start_recovery(&txn, 11100U), "start recovery after NVS fail");
    prov_link_diag_t rec_pending = { .tx_id = txn.tx_id };
    ASSERT_EQ_U32(prov_txn_on_link_update(&txn, &rec_pending, 22000U, 15000U, 10000U),
                  PROV_ACTION_FINISH_OPEN_GATE, "recovery timeout finishes");
    ASSERT_EQ_U32(txn.last_err, PROV_ERR_NVS_COMMIT_FAILED, "NVS_COMMIT_FAILED recorded");
    ASSERT_TRUE(!txn.last_recovered && txn.has_recovery_outcome, "recovered=false on timeout");

    /* 5. Prov Status JSON serialization (normal MTU & low MTU 23B anti-truncation) */
    char st_buf[160];
    size_t st_len = 0U;
    bool st_deg = false;
    ASSERT_TRUE(prov_txn_format_status_json(&txn, 247U, st_buf, sizeof(st_buf), &st_len, &st_deg),
                "full prov status fits 247");
    ASSERT_TRUE(!st_deg && strstr(st_buf, "NVS_COMMIT_FAILED") != NULL &&
                strstr(st_buf, "\"rec\":false") != NULL, "full prov status fields match");
    ASSERT_TRUE(prov_txn_format_status_json(&txn, 23U, st_buf, sizeof(st_buf), &st_len, &st_deg),
                "low MTU prov status degrades cleanly");
    ASSERT_TRUE(st_deg && st_len <= 20U && st_buf[0] == '{' && st_buf[st_len - 1U] == '}',
                "low MTU prov status is valid <=20B JSON");
}

static void test_v15_storage_corrupt_slot_head_mid_and_seq_wrap(void)
{
    /* 1. v3 batch with embedded CRC-corrupt slot: peek_batch + ack_n preserves pending_cnt */
    shim_reset_all();
    ASSERT_EQ_U32(edge_storage_init(), ESP_OK, "v15_1 init");
    ASSERT_TRUE(edge_cache_is_v3_active(), "v15_1 v3 active");
    uint32_t corrupt_before = edge_cache_corrupt_count();
    uint32_t drained_before = edge_cache_total_drained();

    for (uint32_t i = 1; i <= 5; i++) {
        edge_telemetry_record_t rec = {
            .boot_id = 1U, .seq = i, .timestamp_ms = i * 100U,
            .temperature = 25.0f + (float)i, .humidity = 50.0f,
            .light_lux = 300.0f, .relay_state = (i & 1U) != 0U, .quality_mask = 0x07U,
        };
        ASSERT_EQ_U32(edge_cache_push_record(&rec), ESP_OK, "v15_1 push");
    }
    ASSERT_EQ_U32(edge_cache_pending_count(), 5U, "v15_1 pending=5");

    /* Corrupt payload byte inside slot #2 (offset 2*32 + 20) while keeping magic VALID */
    uint8_t *cmem = shim_get_cache_mem();
    cmem[2U * CACHE_V3_ENTRY_SIZE + 20U] ^= 0x55U;

    edge_telemetry_record_t batch[8];
    size_t got = 0;
    ASSERT_EQ_U32(edge_cache_peek_batch(batch, 8U, &got), ESP_OK, "v15_1 peek_batch");
    ASSERT_EQ_U32((uint32_t)got, 4U, "v15_1 got 4 valid recs skipping corrupt slot #2");
    ASSERT_EQ_U32(edge_cache_corrupt_count(), corrupt_before + 1U, "v15_1 corrupt_cnt+1");
    ASSERT_EQ_U32(edge_cache_pending_count(), 4U, "v15_1 pending=4 after corrupt skip");
    ASSERT_EQ_U32(batch[0].seq, 1U, "v15_1 rec0 seq=1");
    ASSERT_EQ_U32(batch[1].seq, 2U, "v15_1 rec1 seq=2");
    ASSERT_EQ_U32(batch[2].seq, 4U, "v15_1 rec2 seq=4");
    ASSERT_EQ_U32(batch[3].seq, 5U, "v15_1 rec3 seq=5");

    /* Verify slot #2 was invalidated with CACHE_V3_MAGIC_SENT (0x5A5AA5B0) */
    uint32_t slot2_magic = 0;
    memcpy(&slot2_magic, cmem + 2U * CACHE_V3_ENTRY_SIZE, sizeof(slot2_magic));
    ASSERT_EQ_U32(slot2_magic, CACHE_V3_MAGIC_SENT, "v15_1 corrupt v3 slot invalidated with v3 SENT magic");

    ASSERT_EQ_U32(edge_cache_ack_n(got), ESP_OK, "v15_1 ack_n 4");
    ASSERT_EQ_U32(edge_cache_pending_count(), 0U, "v15_1 pending=0 (no double decrement)");
    ASSERT_EQ_U32(edge_cache_total_drained(), drained_before + 4U, "v15_1 drained+4");
    ASSERT_EQ_U32(shim_nor_illegal_write_count(), 0U, "v15_1 zero illegal NOR writes");

    /* 2. Corrupt VALID slot 0 and SENT slot 0 must NOT drop remaining valid records in same sector */
    shim_reset_all();
    ASSERT_EQ_U32(edge_storage_init(), ESP_OK, "v15_2 init");
    /* Fill 2 full v3 sectors + 3 records in sector 2 (128 + 128 + 3 = 259 records) */
    for (uint32_t i = 1; i <= 259U; i++) {
        edge_telemetry_record_t rec = {
            .boot_id = 1U, .seq = i, .timestamp_ms = i * 10U,
            .temperature = 20.0f, .humidity = 40.0f, .light_lux = 100.0f,
            .relay_state = false, .quality_mask = 0x07U,
        };
        ASSERT_EQ_U32(edge_cache_push_record(&rec), ESP_OK, "v15_2 push");
    }
    /* Corrupt slot 0 payload in sector 0 (VALID head) and mark slot 0 of sector 1 as SENT with corrupt body */
    cmem = shim_get_cache_mem();
    cmem[20U] ^= 0xFFU; /* sector 0 slot 0 VALID with bad CRC */
    /* Reboot and verify sector 0 slots 1..127 are preserved and read_off starts at slot 1 (seq=2) */
    ASSERT_EQ_U32(edge_storage_init(), ESP_OK, "v15_2 reboot with corrupt VALID slot 0");
    ASSERT_EQ_U32(edge_cache_pending_count(), 258U, "v15_2 pending=258 (only slot 0 corrupt)");
    ASSERT_EQ_U32(edge_cache_peek_batch(batch, 2U, &got), ESP_OK, "v15_2 peek after reboot");
    ASSERT_EQ_U32((uint32_t)got, 2U, "v15_2 peeked 2");
    ASSERT_EQ_U32(batch[0].seq, 2U, "v15_2 first valid is seq=2 (slot 1)");

    /* Now test SENT slot 0 with bad CRC: invalidate sector 0 slot 0 to SENT (body still corrupt), reboot */
    uint32_t v3_sent = CACHE_V3_MAGIC_SENT;
    memcpy(cmem, &v3_sent, sizeof(v3_sent));
    ASSERT_EQ_U32(edge_storage_init(), ESP_OK, "v15_2 reboot with corrupt SENT slot 0");
    ASSERT_EQ_U32(edge_cache_pending_count(), 258U, "v15_2 pending still 258 with SENT bad-CRC slot 0");
    ASSERT_EQ_U32(edge_cache_peek_batch(batch, 1U, &got), ESP_OK, "v15_2 peek after SENT slot 0");
    ASSERT_EQ_U32(batch[0].seq, 2U, "v15_2 first valid still seq=2");

    /* 3. Intermediate sector with half-written dirty slot jump: exact pending_count via tail-slot probe */
    shim_reset_all();
    ASSERT_EQ_U32(edge_storage_init(), ESP_OK, "v15_3 init");
    /* Push 10 records into sector 0 */
    for (uint32_t i = 1; i <= 10U; i++) {
        edge_telemetry_record_t rec = {
            .boot_id = 1U, .seq = i, .timestamp_ms = i * 10U,
            .temperature = 21.0f, .humidity = 45.0f, .light_lux = 200.0f,
            .relay_state = false, .quality_mask = 0x07U,
        };
        ASSERT_EQ_U32(edge_cache_push_record(&rec), ESP_OK, "v15_3 push sec0");
    }
    /* Simulate power-loss half-written uncommitted slot at slot 10 of sector 0 (magic=0xFFFFFFFF, body dirty) */
    cmem = shim_get_cache_mem();
    cmem[10U * CACHE_V3_ENTRY_SIZE + 16U] = 0xAAU;
    /* Reboot: write_off skips dirty slot 10 and aligns to sector 1 */
    ASSERT_EQ_U32(edge_storage_init(), ESP_OK, "v15_3 reboot after half-write");
    ASSERT_EQ_U32(edge_cache_pending_count(), 10U, "v15_3 pending=10 after half-write");
    /* Push 5 records into sector 1, making sector 0 an intermediate VALID-head sector with only 10 slots! */
    for (uint32_t i = 11U; i <= 15U; i++) {
        edge_telemetry_record_t rec = {
            .boot_id = 1U, .seq = i, .timestamp_ms = i * 10U,
            .temperature = 21.0f, .humidity = 45.0f, .light_lux = 200.0f,
            .relay_state = false, .quality_mask = 0x07U,
        };
        ASSERT_EQ_U32(edge_cache_push_record(&rec), ESP_OK, "v15_3 push sec1");
    }
    /* Reboot again: tail-slot probe on intermediate sector 0 detects empty last slot and fine-scans -> exact 15 */
    ASSERT_EQ_U32(edge_storage_init(), ESP_OK, "v15_3 reboot with half-filled intermediate sec0");
    ASSERT_EQ_U32(edge_cache_pending_count(), 15U, "v15_3 exact pending=15 (not 128+5=133)");

    /* 4. 32-bit seq_id wrap-around across 0xFFFFFFFE -> 1 for both cache and syslog */
    ASSERT_TRUE(!edge_seq_is_newer(0U, 1U) && !edge_seq_is_newer(1U, 0U), "v15_4 seq=0 guard");
    ASSERT_TRUE(!edge_seq_is_newer(0xFFFFFFFFU, 1U) && !edge_seq_is_newer(1U, 0xFFFFFFFFU), "v15_4 seq=0xFFFFFFFF guard");
    ASSERT_TRUE(edge_seq_is_newer(1U, 0xFFFFFFFEU), "v15_4 1 newer than 0xFFFFFFFE");
    ASSERT_TRUE(!edge_seq_is_newer(0xFFFFFFFEU, 1U), "v15_4 0xFFFFFFFE older than 1");
    ASSERT_EQ_U32(edge_seq_diff(2U, 0xFFFFFFFDU), 3U, "v15_4 diff(2, 0xFFFFFFFD)==3");

    shim_reset_all();
    /* Hand-craft 2 v3 sectors in cache flash crossing 0xFFFFFFFE -> 1:
     * sector 0: 128 full slots seq 0xFFFFFF7F .. 0xFFFFFFFE
     * sector 1: 2 slots seq 1, 2 */
    cmem = shim_get_cache_mem();
    const uint32_t sec0_start_seq = 0xFFFFFFFEU - 127U; /* 0xFFFFFF7F */
    for (uint32_t i = 0; i < 130U; i++) {
        uint32_t seq_id = (i < 128U) ? (sec0_start_seq + i) : (i - 127U);
        edge_telemetry_record_t rec = {
            .boot_id = 1U, .seq = 100U + i, .timestamp_ms = (i + 1U) * 1000U,
            .temperature = 25.0f, .humidity = 50.0f, .light_lux = 100.0f,
            .relay_state = false, .quality_mask = 0x07U,
        };
        cache_entry_v3_t e;
        edge_cache_encode_v3_entry(&rec, seq_id, &e);
        e.magic = CACHE_V3_MAGIC_VALID;
        uint32_t sec  = i / 128U;
        uint32_t slot = i % 128U;
        memcpy(cmem + sec * FLASH_SECTOR_SIZE + slot * CACHE_V3_ENTRY_SIZE, &e, sizeof(e));
    }
    /* Hand-craft 4 syslog v2 entries crossing 0xFFFFFFFE -> 1 */
    const uint32_t wrap_seqs[4] = { 0xFFFFFFFDU, 0xFFFFFFFEU, 1U, 2U };
    uint8_t *lmem = shim_get_syslog_mem();
    for (uint32_t i = 0; i < 4U; i++) {
        syslog_entry_t le;
        memset(&le, 0xFF, sizeof(le));
        le.magic        = SYSLOG_MAGIC_V2;
        le.level        = (uint8_t)GW_LOG_INFO;
        le.boot_id_lo   = 1U;
        le.seq_id       = wrap_seqs[i];
        le.timestamp_ms = (i + 1U) * 1000U;
        snprintf(le.msg, sizeof(le.msg), "wrap_%lu", (unsigned long)i);
        memcpy(lmem + i * SYSLOG_ENTRY_SIZE, &le, sizeof(le));
    }

    ASSERT_EQ_U32(edge_storage_init(), ESP_OK, "v15_4 init across wrap");
    ASSERT_EQ_U32(edge_cache_pending_count(), 130U, "v15_4 cache pending=130 across wrap");
    ASSERT_EQ_U32(edge_cache_peek_batch(batch, 4U, &got), ESP_OK, "v15_4 cache peek wrap");
    ASSERT_EQ_U32((uint32_t)got, 4U, "v15_4 cache got=4");
    ASSERT_EQ_U32(batch[0].seq, 100U, "v15_4 oldest is 0xFFFFFF7F (sample 100)");
    ASSERT_EQ_U32(batch[1].seq, 101U, "v15_4 second is 0xFFFFFF80 (sample 101)");

    /* Push one more cache record and verify it appends at sector 1 slot 2 with seq=3 */
    edge_telemetry_record_t extra = {
        .boot_id = 1U, .seq = 230U, .timestamp_ms = 5000U,
        .temperature = 25.0f, .humidity = 50.0f, .light_lux = 100.0f,
        .relay_state = false, .quality_mask = 0x07U,
    };
    ASSERT_EQ_U32(edge_cache_push_record(&extra), ESP_OK, "v15_4 push after wrap");
    ASSERT_EQ_U32(edge_cache_pending_count(), 131U, "v15_4 pending=131");
    uint32_t pushed_seq = 0;
    memcpy(&pushed_seq, cmem + FLASH_SECTOR_SIZE + 2U * CACHE_V3_ENTRY_SIZE + 4U, sizeof(pushed_seq));
    ASSERT_EQ_U32(pushed_seq, 3U, "v15_4 pushed record got seq_id=3");

    /* Syslog reverse read across 2 -> 1 -> 0xFFFFFFFE -> 0xFFFFFFFD */
    ASSERT_EQ_U32(edge_syslog_count(), 4U, "v15_4 syslog cnt=4");
    edge_syslog_record_t lrecs[4];
    size_t lgot = edge_syslog_read_reverse(0U, lrecs, 4U);
    ASSERT_EQ_U32((uint32_t)lgot, 4U, "v15_4 syslog reverse read all 4 across wrap");
    ASSERT_TRUE(strcmp(lrecs[0].msg, "wrap_3") == 0, "v15_4 syslog newest is wrap_3");
    ASSERT_TRUE(strcmp(lrecs[1].msg, "wrap_2") == 0, "v15_4 syslog #2 is wrap_2");
    ASSERT_TRUE(strcmp(lrecs[2].msg, "wrap_1") == 0, "v15_4 syslog #3 is wrap_1");
    ASSERT_TRUE(strcmp(lrecs[3].msg, "wrap_0") == 0, "v15_4 syslog oldest is wrap_0");
}

static void host_hmac_sha256_hex(const char *key, const char *msg, char out_hex[65])
{
    uint8_t mac[32];
    const mbedtls_md_info_t *info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    (void)mbedtls_md_hmac(info, (const unsigned char *)key, strlen(key),
                          (const unsigned char *)msg, strlen(msg), mac);
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < 32U; i++) {
        out_hex[i * 2U]      = hex[mac[i] >> 4];
        out_hex[i * 2U + 1U] = hex[mac[i] & 0x0FU];
    }
    out_hex[64] = '\0';
}

static void test_v15_cmd_auth_real_c_hmac_dup_keys_and_boot_id(void)
{
    const char *key = "test-only-hmac-key-not-for-prod!";
    shim_reset_all();
    ASSERT_EQ_U32(edge_storage_init(), ESP_OK, "auth init storage");
    uint32_t boot1 = edge_storage_get_boot_id();
    ASSERT_TRUE(boot1 >= 1U, "auth boot1 >= 1");

    /* Provision key via nvs_set_str into gw_sec/cmd_hmac_key */
    nvs_handle_t h = 0;
    ASSERT_EQ_U32(nvs_open("gw_sec", NVS_READWRITE, &h), ESP_OK, "auth open gw_sec");
    ASSERT_EQ_U32(nvs_set_str(h, "cmd_hmac_key", key), ESP_OK, "auth set_str key");
    ASSERT_EQ_U32(nvs_commit(h), ESP_OK, "auth commit key");
    nvs_close(h);

    ASSERT_EQ_U32(cmd_auth_init(), ESP_OK, "cmd_auth_init ok");
    ASSERT_TRUE(cmd_auth_has_key(), "cmd_auth_has_key true");

    const char *err = NULL;

    /* 1. Baseline valid signed command (time_synced=true) & uppercase hex */
    const char *canon1 = "{\"cmd\":\"get_status\",\"nonce\":\"n1\",\"ts\":1732950000}";
    char sig1[65];
    host_hmac_sha256_hex(key, canon1, sig1);
    char json1[256];
    snprintf(json1, sizeof(json1),
             "{\"cmd\":\"get_status\",\"ts\":1732950000,\"nonce\":\"n1\",\"sig\":\"%s\"}", sig1);
    cJSON *j1 = cJSON_Parse(json1);
    ASSERT_TRUE(cmd_auth_verify(j1, true, 1732950010, &err), "auth baseline valid");
    /* Replay same nonce -> auth_replay */
    ASSERT_TRUE(!cmd_auth_verify(j1, true, 1732950011, &err) && strcmp(err, "auth_replay") == 0,
                "auth replay rejected");
    cJSON_Delete(j1);

    /* Uppercase hex accepted */
    const char *canon_up = "{\"cmd\":\"get_status\",\"nonce\":\"n_up\",\"ts\":1732950000}";
    char sig_up[65];
    host_hmac_sha256_hex(key, canon_up, sig_up);
    for (size_t i = 0; i < 64U; i++) {
        if (sig_up[i] >= 'a' && sig_up[i] <= 'f') sig_up[i] = (char)(sig_up[i] - 'a' + 'A');
    }
    snprintf(json1, sizeof(json1),
             "{\"cmd\":\"get_status\",\"ts\":1732950000,\"nonce\":\"n_up\",\"sig\":\"%s\"}", sig_up);
    cJSON *jup = cJSON_Parse(json1);
    ASSERT_TRUE(cmd_auth_verify(jup, true, 1732950000, &err), "auth uppercase hex accepted");
    cJSON_Delete(jup);

    /* Tampered payload must NOT pollute nonce cache */
    const char *canon_tamper = "{\"cmd\":\"set_relay\",\"nonce\":\"n_t\",\"state\":1,\"ts\":1732950000}";
    char sig_t[65];
    host_hmac_sha256_hex(key, canon_tamper, sig_t);
    snprintf(json1, sizeof(json1),
             "{\"cmd\":\"set_relay\",\"state\":0,\"ts\":1732950000,\"nonce\":\"n_t\",\"sig\":\"%s\"}", sig_t);
    cJSON *jt_bad = cJSON_Parse(json1);
    ASSERT_TRUE(!cmd_auth_verify(jt_bad, true, 1732950000, &err) && strcmp(err, "auth_invalid_sig") == 0,
                "auth tampered rejected");
    cJSON_Delete(jt_bad);
    snprintf(json1, sizeof(json1),
             "{\"cmd\":\"set_relay\",\"state\":1,\"ts\":1732950000,\"nonce\":\"n_t\",\"sig\":\"%s\"}", sig_t);
    cJSON *jt_ok = cJSON_Parse(json1);
    ASSERT_TRUE(cmd_auth_verify(jt_ok, true, 1732950000, &err), "auth real cmd after tamper accepted");
    cJSON_Delete(jt_ok);

    /* 2. Duplicate keys rejected at entry (even unsigned dev-bypass or double sig) */
    cJSON *jdup_unsigned = cJSON_Parse("{\"cmd\":\"get_status\",\"cmd\":\"reboot\"}");
    ASSERT_TRUE(!cmd_auth_verify(jdup_unsigned, true, 1732950000, &err) &&
                strcmp(err, "invalid_json") == 0, "dup cmd key rejected before DEV_BYPASS");
    cJSON_Delete(jdup_unsigned);

    snprintf(json1, sizeof(json1),
             "{\"cmd\":\"get_status\",\"ts\":1732950000,\"nonce\":\"n_dup\",\"sig\":\"%s\",\"sig\":\"%s\"}",
             sig1, sig1);
    cJSON *jdup_sig = cJSON_Parse(json1);
    ASSERT_TRUE(!cmd_auth_verify(jdup_sig, true, 1732950000, &err) &&
                strcmp(err, "invalid_json") == 0, "dup sig key rejected as invalid_json");
    cJSON_Delete(jdup_sig);

    /* 3. SNTP unsynced requires matching boot_id and blocks cross-reboot replay */
    const char *canon_unsync_noboot = "{\"cmd\":\"get_status\",\"nonce\":\"u0\",\"ts\":50}";
    char sig_u0[65];
    host_hmac_sha256_hex(key, canon_unsync_noboot, sig_u0);
    snprintf(json1, sizeof(json1),
             "{\"cmd\":\"get_status\",\"ts\":50,\"nonce\":\"u0\",\"sig\":\"%s\"}", sig_u0);
    cJSON *ju0 = cJSON_Parse(json1);
    ASSERT_TRUE(!cmd_auth_verify(ju0, false, 55, &err) && strcmp(err, "auth_boot_mismatch") == 0,
                "unsynced without boot rejected");
    cJSON_Delete(ju0);

    char canon_u1[128];
    snprintf(canon_u1, sizeof(canon_u1),
             "{\"boot\":%lu,\"cmd\":\"get_status\",\"nonce\":\"u1\",\"ts\":50}",
             (unsigned long)boot1);
    char sig_u1[65];
    host_hmac_sha256_hex(key, canon_u1, sig_u1);
    snprintf(json1, sizeof(json1),
             "{\"boot\":%lu,\"cmd\":\"get_status\",\"ts\":50,\"nonce\":\"u1\",\"sig\":\"%s\"}",
             (unsigned long)boot1, sig_u1);
    cJSON *ju1 = cJSON_Parse(json1);
    ASSERT_TRUE(cmd_auth_verify(ju1, false, 55, &err), "unsynced with current boot_id accepted");

    /* Simulate reboot: boot_id increments -> same signed packet is permanently rejected */
    ASSERT_EQ_U32(edge_storage_init(), ESP_OK, "auth simulated reboot");
    ASSERT_EQ_U32(cmd_auth_init(), ESP_OK, "cmd_auth_init after reboot");
    ASSERT_TRUE(edge_storage_get_boot_id() == boot1 + 1U, "boot_id incremented on reboot");
    ASSERT_TRUE(!cmd_auth_verify(ju1, false, 55, &err) && strcmp(err, "auth_boot_mismatch") == 0,
                "cross-reboot replay blocked by boot_id");
    cJSON_Delete(ju1);
}

static void test_v15_gw_net_v2_v1_compat_and_mqtt_cred_merge(void)
{
    /* 1. Legacy v1 (308B) blob lossless load into v2 without writing NVS */
    typedef struct {
        uint32_t magic;
        uint16_t version;
        uint16_t reserved;
        char     wifi_ssid[33];
        char     wifi_pass[65];
        struct {
            char uri[128];
            char client_id[64];
        } mqtt;
        uint8_t  has_wifi;
        uint8_t  has_mqtt;
        uint8_t  pad[4];
        uint32_t crc32;
    } test_net_v1_t;
    _Static_assert(sizeof(test_net_v1_t) == 308U, "test_net_v1_t must be 308B");

    shim_reset_all();
    ASSERT_EQ_U32(edge_storage_init(), ESP_OK, "v15_net init");

    test_net_v1_t v1;
    memset(&v1, 0, sizeof(v1));
    v1.magic    = GW_NET_CFG_MAGIC;
    v1.version  = GW_NET_CFG_VERSION_V1;
    v1.has_wifi = 1U;
    v1.has_mqtt = 1U;
    strcpy(v1.wifi_ssid, "LegacyAP");
    strcpy(v1.wifi_pass, "legacy_secret_123");
    strcpy(v1.mqtt.uri, "mqtt://old.broker:1883");
    strcpy(v1.mqtt.client_id, "gw_v1");
    v1.crc32 = esp_rom_crc32_le(0, (const uint8_t *)&v1, offsetof(test_net_v1_t, crc32));

    nvs_handle_t h = 0;
    ASSERT_EQ_U32(nvs_open("gw_net", NVS_READWRITE, &h), ESP_OK, "v15_net open");
    ASSERT_EQ_U32(nvs_set_blob(h, "net_cfg", &v1, sizeof(v1)), ESP_OK, "v15_net write v1");
    ASSERT_EQ_U32(nvs_commit(h), ESP_OK, "v15_net commit v1");
    nvs_close(h);

    uint32_t commits_before = shim_nvs_commit_count();
    gateway_net_config_t loaded;
    ASSERT_EQ_U32(edge_net_config_load(&loaded), ESP_OK, "v15_net load v1->v2");
    ASSERT_EQ_U32(shim_nvs_commit_count(), commits_before, "v15_net load v1 does not wear NVS");
    ASSERT_EQ_U32(loaded.version, GW_NET_CFG_VERSION, "v15_net upgraded to v2");
    ASSERT_TRUE(strcmp(loaded.wifi_ssid, "LegacyAP") == 0, "v15_net v1 ssid preserved");
    ASSERT_TRUE(strcmp(loaded.mqtt.uri, "mqtt://old.broker:1883") == 0, "v15_net v1 uri preserved");
    ASSERT_TRUE(loaded.mqtt.username[0] == '\0' && loaded.mqtt.password[0] == '\0',
                "v15_net v1 empty mqtt creds");

    /* 2. Save v2 with MQTT username/password + wear protection (no-op second save) */
    strcpy(loaded.mqtt.username, "factory_user");
    strcpy(loaded.mqtt.password, "s3cr3t_mqtt_pw!");
    ASSERT_EQ_U32(edge_net_config_save(&loaded), ESP_OK, "v15_net save v2");
    uint32_t commits_after_save = shim_nvs_commit_count();
    ASSERT_EQ_U32(commits_after_save, commits_before + 1U, "v15_net save v2 commits once");
    ASSERT_EQ_U32(edge_net_config_save(&loaded), ESP_OK, "v15_net identical save");
    ASSERT_EQ_U32(shim_nvs_commit_count(), commits_after_save, "v15_net identical save skips commit");

    gateway_net_config_t loaded2;
    ASSERT_EQ_U32(edge_net_config_load(&loaded2), ESP_OK, "v15_net reload v2");
    ASSERT_TRUE(strcmp(loaded2.mqtt.username, "factory_user") == 0 &&
                strcmp(loaded2.mqtt.password, "s3cr3t_mqtt_pw!") == 0,
                "v15_net mqtt creds roundtrip");

    /* 3. ble_prov_core: <=512B ATT limit, username/password parse & control-char rejection */
    ASSERT_EQ_U32(BLE_PROV_MAX_JSON_LEN, 512U, "v15_net BLE ATT 512B cap locked");
    const char *j_cred = "{\"mqtt\":{\"uri\":\"mqtts://priv.local:8883\",\"username\":\"u1\",\"password\":\"p1\"}}";
    ble_prov_req_t req;
    ASSERT_EQ_U32(ble_prov_parse_json(j_cred, strlen(j_cred), true, &req),
                  BLE_PROV_PARSE_OK, "v15_net parse mqtt creds");
    ASSERT_TRUE(req.has_mqtt_username && req.has_mqtt_password &&
                strcmp(req.mqtt_username, "u1") == 0 && strcmp(req.mqtt_password, "p1") == 0,
                "v15_net parsed creds match");

    const char *j_ctrl = "{\"mqtt\":{\"uri\":\"mqtt://a.b\",\"username\":\"bad\\nuser\"}}";
    ASSERT_EQ_U32(ble_prov_parse_json(j_ctrl, strlen(j_ctrl), false, &req),
                  BLE_PROV_PARSE_INVALID_FIELD, "v15_net control char in username rejected");

    /* 4. prov_txn merge_target_config: inherit same URI, clear on URI change, explicit clear */
    prov_txn_t txn;
    prov_txn_init(&txn);
    prov_net_snapshot_t old_snap;
    memset(&old_snap, 0, sizeof(old_snap));
    old_snap.has_wifi = true;
    old_snap.has_mqtt = true;
    strcpy(old_snap.ssid, "PlantWiFi");
    strcpy(old_snap.pass, "plantpass123");
    strcpy(old_snap.mqtt_uri, "mqtts://broker-a.local:8883");
    strcpy(old_snap.mqtt_username, "user_a");
    strcpy(old_snap.mqtt_password, "pass_a");

    prov_precond_t pre = { .window_type = PROV_WINDOW_PHYSICAL };

    /* 4a. Same URI without username/password -> inherits old creds */
    const char *j_same_uri = "{\"mqtt\":{\"uri\":\"mqtts://broker-a.local:8883\",\"client_id\":\"cid2\"}}";
    ASSERT_EQ_U32(ble_prov_parse_json(j_same_uri, strlen(j_same_uri), true, &req), BLE_PROV_PARSE_OK, "parse 4a");
    ASSERT_EQ_U32(prov_txn_begin(&txn, &req, &pre, &old_snap, 1000U), PROV_ERR_NONE, "begin 4a");
    ASSERT_TRUE(strcmp(txn.target_cfg.mqtt_username, "user_a") == 0 &&
                strcmp(txn.target_cfg.mqtt_password, "pass_a") == 0,
                "same URI inherits old mqtt creds");

    /* 4b. Different URI without username/password -> clears old creds to prevent cross-broker leak */
    prov_txn_init(&txn);
    const char *j_new_uri = "{\"mqtt\":{\"uri\":\"mqtts://broker-b.local:8883\"}}";
    ASSERT_EQ_U32(ble_prov_parse_json(j_new_uri, strlen(j_new_uri), true, &req), BLE_PROV_PARSE_OK, "parse 4b");
    ASSERT_EQ_U32(prov_txn_begin(&txn, &req, &pre, &old_snap, 2000U), PROV_ERR_NONE, "begin 4b");
    ASSERT_TRUE(txn.target_cfg.mqtt_username[0] == '\0' && txn.target_cfg.mqtt_password[0] == '\0',
                "changed URI clears old mqtt creds");
    /* Verify old_cfg still intact for rollback */
    ASSERT_TRUE(strcmp(txn.old_cfg.mqtt_username, "user_a") == 0 &&
                strcmp(txn.old_cfg.mqtt_password, "pass_a") == 0,
                "old_cfg preserved for rollback");

    /* 4c. Same URI with explicit empty string -> clears creds */
    prov_txn_init(&txn);
    const char *j_clear = "{\"mqtt\":{\"uri\":\"mqtts://broker-a.local:8883\",\"username\":\"\",\"password\":\"\"}}";
    ASSERT_EQ_U32(ble_prov_parse_json(j_clear, strlen(j_clear), true, &req), BLE_PROV_PARSE_OK, "parse 4c");
    ASSERT_EQ_U32(prov_txn_begin(&txn, &req, &pre, &old_snap, 3000U), PROV_ERR_NONE, "begin 4c");
    ASSERT_TRUE(txn.target_cfg.mqtt_username[0] == '\0' && txn.target_cfg.mqtt_password[0] == '\0',
                "explicit empty string clears mqtt creds");
}

static void test_v15_modbus_write_exception_and_backoff_relay_sync(void)
{
    shim_reset_all();
    ASSERT_EQ_U32(modbus_rtu_init(UART_NUM_1, 17, 18, 9600), ESP_OK, "v15_mb init");

    /* 1. 0x06 exception response (5 bytes: addr, 0x86, code, crc_lo, crc_hi) fails fast */
    uint8_t exc[5] = { MODBUS_RELAY_SLAVE_ADDR, 0x86U, 0x02U, 0, 0 };
    uint16_t crc = modbus_crc16(exc, 3U);
    exc[3] = (uint8_t)(crc & 0xFFU);
    exc[4] = (uint8_t)(crc >> 8);
    shim_uart_reset();
    shim_uart_set_rx(exc, sizeof(exc));
    ASSERT_EQ_ERR(modbus_write_single_register(MODBUS_RELAY_SLAVE_ADDR, MODBUS_RELAY_REG_ADDR, 1U),
                  ESP_ERR_INVALID_RESPONSE, "v15_mb 0x06 exception frame returns INVALID_RESPONSE");
    ASSERT_TRUE(!modbus_get_relay_state(), "v15_mb failed direct set_relay does not mutate desired state");

    /* 2. Startup desired relay state preserved across failure & synced respecting offline backoff */
    shim_uart_reset(); /* no RX -> timeout */
    modbus_set_desired_relay_state(true);
    ASSERT_TRUE(modbus_get_relay_state(), "v15_mb desired relay=true preserved for NVS");
    ASSERT_TRUE(!modbus_is_relay_synced(), "v15_mb relay not yet synced");

    /* Drive 5 poll failures so slave 0x01 enters offline backoff (skip_remaining=2) */
    gateway_telemetry_t tel;
    for (int i = 0; i < 5; i++) {
        shim_uart_set_rx(NULL, 0);
        modbus_poll_all(&tel);
    }
    ASSERT_TRUE(!modbus_is_relay_synced(), "v15_mb still unsynced while slave offline");

    /* Next 2 cycles: slave 0x01 must be skipped by backoff (only slave 0x02 polled = 1 TX per cycle) */
    uint32_t tx_before_skip = shim_uart_tx_count();
    shim_uart_set_rx(NULL, 0);
    modbus_poll_all(&tel);
    uint32_t tx_after_skip1 = shim_uart_tx_count();
    ASSERT_EQ_U32(tx_after_skip1 - tx_before_skip, 0U, "v15_mb both offline slaves skipped during backoff");

    /* When slave 0x01 comes back on probe cycle, relay sync echo succeeds */
    uint8_t echo[8] = {
        MODBUS_RELAY_SLAVE_ADDR, 0x06U,
        (uint8_t)(MODBUS_RELAY_REG_ADDR >> 8), (uint8_t)(MODBUS_RELAY_REG_ADDR & 0xFFU),
        0x00U, 0x01U, 0, 0
    };
    uint16_t ecrc = modbus_crc16(echo, 6U);
    echo[6] = (uint8_t)(ecrc & 0xFFU);
    echo[7] = (uint8_t)(ecrc >> 8);

    /* Cycle 2 of backoff skip -> still skipped */
    shim_uart_set_rx(NULL, 0);
    modbus_poll_all(&tel);
    ASSERT_TRUE(!modbus_is_relay_synced(), "v15_mb still skipped on skip cycle 2");

    /* Probe cycle: provide valid 0x06 echo -> relay becomes synced! */
    shim_uart_set_rx(echo, sizeof(echo));
    modbus_poll_all(&tel);
    ASSERT_TRUE(modbus_is_relay_synced(), "v15_mb relay synced on probe cycle");
    ASSERT_TRUE(modbus_get_relay_state(), "v15_mb relay remains true");
}

static void test_v15_audit_p0_cache_drain_and_p1_auth_bounds(void)
{
    edge_telemetry_record_t batch[8];
    size_t got = 0;

    /* P0-1: Half-filled intermediate sector (dirty-slot jump) full drain with batch_size=8 */
    shim_reset_all();
    ASSERT_EQ_U32(edge_storage_init(), ESP_OK, "p0_1 init");
    for (uint32_t i = 1; i <= 10U; i++) {
        edge_telemetry_record_t rec = {
            .boot_id = 1U, .seq = i, .timestamp_ms = i * 10U,
            .temperature = 21.0f, .humidity = 45.0f, .light_lux = 200.0f,
            .relay_state = false, .quality_mask = 0x07U,
        };
        ASSERT_EQ_U32(edge_cache_push_record(&rec), ESP_OK, "p0_1 push sec0");
    }
    uint8_t *cmem = shim_get_cache_mem();
    cmem[10U * CACHE_V3_ENTRY_SIZE + 16U] = 0xAAU; /* half-written uncommitted slot 10 */
    ASSERT_EQ_U32(edge_storage_init(), ESP_OK, "p0_1 reboot 1");
    for (uint32_t i = 11U; i <= 15U; i++) {
        edge_telemetry_record_t rec = {
            .boot_id = 1U, .seq = i, .timestamp_ms = i * 10U,
            .temperature = 21.0f, .humidity = 45.0f, .light_lux = 200.0f,
            .relay_state = false, .quality_mask = 0x07U,
        };
        ASSERT_EQ_U32(edge_cache_push_record(&rec), ESP_OK, "p0_1 push sec1");
    }
    ASSERT_EQ_U32(edge_storage_init(), ESP_OK, "p0_1 reboot 2");
    ASSERT_EQ_U32(edge_cache_pending_count(), 15U, "p0_1 pending=15 before drain");

    uint32_t drained_seqs[16] = {0};
    uint32_t drained_total = 0;
    while (edge_cache_pending_count() > 0U) {
        esp_err_t perr = edge_cache_peek_batch(batch, 8U, &got);
        ASSERT_EQ_ERR(perr, ESP_OK, "p0_1 peek_batch must not return NOT_FOUND early");
        if (perr != ESP_OK) {
            break;
        }
        for (size_t k = 0; k < got && drained_total < 16U; k++) {
            drained_seqs[drained_total++] = batch[k].seq;
        }
        ASSERT_EQ_ERR(edge_cache_ack_n(got), ESP_OK, "p0_1 ack_n");
    }
    ASSERT_EQ_U32(drained_total, 15U, "p0_1 all 15 records drained across half-filled sector");
    ASSERT_EQ_U32(edge_cache_pending_count(), 0U, "p0_1 pending=0 after full drain");
    for (uint32_t i = 0; i < 15U; i++) {
        ASSERT_EQ_U32(drained_seqs[i], i + 1U, "p0_1 FIFO seq order preserved");
    }

    /* P0-2: Pre-existing corrupt VALID slots (both pos>0 in sec0 and pos==0 in sec1)
     * must NOT double-decrement pending_cnt during drain after reboot. */
    shim_reset_all();
    ASSERT_EQ_U32(edge_storage_init(), ESP_OK, "p0_2 init");
    for (uint32_t i = 1; i <= 133U; i++) {
        edge_telemetry_record_t rec = {
            .boot_id = 1U, .seq = i, .timestamp_ms = i * 10U,
            .temperature = 22.0f, .humidity = 50.0f, .light_lux = 150.0f,
            .relay_state = false, .quality_mask = 0x07U,
        };
        ASSERT_EQ_U32(edge_cache_push_record(&rec), ESP_OK, "p0_2 push");
    }
    cmem = shim_get_cache_mem();
    /* Corrupt sec0 slot 5 (pos>0, seq=6) and sec1 slot 0 (pos==0, seq=129) */
    cmem[5U * CACHE_V3_ENTRY_SIZE + 20U] ^= 0xFFU;
    cmem[FLASH_SECTOR_SIZE + 20U]        ^= 0xFFU;
    /* Also corrupt sec0 last slot (slot 127, seq=128) so sec0 is fine-scanned at boot */
    cmem[127U * CACHE_V3_ENTRY_SIZE + 20U] ^= 0xFFU;

    ASSERT_EQ_U32(edge_storage_init(), ESP_OK, "p0_2 reboot with 3 corrupt VALID slots");
    ASSERT_EQ_U32(edge_cache_pending_count(), 130U, "p0_2 exact pending=130");

    uint32_t p02_drained = 0;
    uint32_t p02_last_seq = 0;
    while (edge_cache_pending_count() > 0U) {
        esp_err_t perr = edge_cache_peek_batch(batch, 8U, &got);
        ASSERT_EQ_ERR(perr, ESP_OK, "p0_2 peek_batch");
        if (perr != ESP_OK) {
            break;
        }
        for (size_t k = 0; k < got; k++) {
            p02_last_seq = batch[k].seq;
            p02_drained++;
        }
        ASSERT_EQ_ERR(edge_cache_ack_n(got), ESP_OK, "p0_2 ack_n");
    }
    ASSERT_EQ_U32(p02_drained, 130U, "p0_2 all 130 valid records drained without double-decrement");
    ASSERT_EQ_U32(p02_last_seq, 133U, "p0_2 tail record seq=133 preserved");
    ASSERT_EQ_U32(edge_cache_pending_count(), 0U, "p0_2 pending=0");

    /* P0-3: Cross-sector peek_batch must NOT invalidate sec1 slot 0 before sec0 tail PUBACK */
    shim_reset_all();
    ASSERT_EQ_U32(edge_storage_init(), ESP_OK, "p0_3 init");
    for (uint32_t i = 1; i <= 133U; i++) {
        edge_telemetry_record_t rec = {
            .boot_id = 1U, .seq = i, .timestamp_ms = i * 10U,
            .temperature = 23.0f, .humidity = 55.0f, .light_lux = 180.0f,
            .relay_state = false, .quality_mask = 0x07U,
        };
        ASSERT_EQ_U32(edge_cache_push_record(&rec), ESP_OK, "p0_3 push");
    }
    /* Drain first 124 records of sec0 -> sec0 now has SENT head and 4 VALID tail slots (125..128) */
    for (uint32_t d = 0; d < 124U; d += 4U) {
        ASSERT_EQ_ERR(edge_cache_peek_batch(batch, 4U, &got), ESP_OK, "p0_3 drain head");
        ASSERT_EQ_U32((uint32_t)got, 4U, "p0_3 drain 4");
        ASSERT_EQ_ERR(edge_cache_ack_n(4U), ESP_OK, "p0_3 ack 4");
    }
    /* Corrupt sec1 slot 0 (seq=129) so it is VALID with bad CRC */
    cmem = shim_get_cache_mem();
    cmem[FLASH_SECTOR_SIZE + 20U] ^= 0xFFU;

    /* peek_batch(8) reads sec0 slots 124..127 (4 records) and MUST stop before mutating sec1 slot 0 */
    ASSERT_EQ_ERR(edge_cache_peek_batch(batch, 8U, &got), ESP_OK, "p0_3 peek across boundary");
    ASSERT_EQ_U32((uint32_t)got, 4U, "p0_3 stopped at 4 records before corrupt sec1 slot 0");
    uint32_t sec1_head_magic = 0;
    memcpy(&sec1_head_magic, cmem + FLASH_SECTOR_SIZE, sizeof(sec1_head_magic));
    ASSERT_EQ_U32(sec1_head_magic, CACHE_V3_MAGIC_VALID, "p0_3 sec1 slot 0 NOT prematurely marked SENT");

    /* Simulate power-loss reboot BEFORE PUBACK: all 8 valid records (125..128 + 130..133) must survive! */
    ASSERT_EQ_U32(edge_storage_init(), ESP_OK, "p0_3 reboot before PUBACK");
    ASSERT_EQ_U32(edge_cache_pending_count(), 8U, "p0_3 all 8 unacked records survive reboot");

    uint32_t p03_seqs[8] = {0};
    uint32_t p03_cnt = 0;
    while (edge_cache_pending_count() > 0U) {
        esp_err_t perr = edge_cache_peek_batch(batch, 8U, &got);
        ASSERT_EQ_ERR(perr, ESP_OK, "p0_3 drain after reboot");
        if (perr != ESP_OK) {
            break;
        }
        for (size_t k = 0; k < got && p03_cnt < 8U; k++) {
            p03_seqs[p03_cnt++] = batch[k].seq;
        }
        ASSERT_EQ_ERR(edge_cache_ack_n(got), ESP_OK, "p0_3 ack after reboot");
    }
    ASSERT_EQ_U32(p03_cnt, 8U, "p0_3 drained all 8 surviving records");
    ASSERT_EQ_U32(p03_seqs[0], 125U, "p0_3 first surviving is seq=125");
    ASSERT_EQ_U32(p03_seqs[3], 128U, "p0_3 fourth surviving is seq=128");
    ASSERT_EQ_U32(p03_seqs[4], 130U, "p0_3 fifth surviving is seq=130");
    ASSERT_EQ_U32(p03_seqs[7], 133U, "p0_3 last surviving is seq=133");

    /* P1-6: cmd_auth_verify() huge float boot/ts must be cleanly rejected without C11 UB */
    shim_reset_all();
    ASSERT_EQ_U32(edge_storage_init(), ESP_OK, "p1_6 init");
    const char *key = "0123456789abcdef0123456789abcdef";
    nvs_handle_t h = 0;
    ASSERT_EQ_U32(nvs_open("gw_sec", NVS_READWRITE, &h), ESP_OK, "p1_6 open gw_sec");
    ASSERT_EQ_U32(nvs_set_str(h, "cmd_hmac_key", key), ESP_OK, "p1_6 set key");
    ASSERT_EQ_U32(nvs_commit(h), ESP_OK, "p1_6 commit");
    nvs_close(h);
    ASSERT_EQ_U32(cmd_auth_init(), ESP_OK, "p1_6 cmd_auth_init");

    const char *err = NULL;
    const char *huge_boot_json =
        "{\"cmd\":\"reboot\",\"boot\":1e20,\"ts\":100,\"nonce\":\"hb1\","
        "\"sig\":\"0000000000000000000000000000000000000000000000000000000000000000\"}";
    cJSON *jb = cJSON_Parse(huge_boot_json);
    ASSERT_TRUE(jb != NULL, "p1_6 parse huge boot");
    ASSERT_TRUE(!cmd_auth_verify(jb, false, 100, &err), "p1_6 huge boot rejected");
    ASSERT_TRUE(err && strcmp(err, "auth_boot_mismatch") == 0, "p1_6 huge boot err");
    cJSON_Delete(jb);

    const char *huge_ts_json =
        "{\"cmd\":\"reboot\",\"ts\":1e30,\"nonce\":\"ht1\","
        "\"sig\":\"0000000000000000000000000000000000000000000000000000000000000000\"}";
    cJSON *jt = cJSON_Parse(huge_ts_json);
    ASSERT_TRUE(jt != NULL, "p1_6 parse huge ts");
    ASSERT_TRUE(!cmd_auth_verify(jt, true, 1732950000, &err), "p1_6 huge ts rejected");
    ASSERT_TRUE(err && strcmp(err, "auth_expired") == 0, "p1_6 huge ts err");
    cJSON_Delete(jt);

    const char *neg_huge_ts_json =
        "{\"cmd\":\"reboot\",\"ts\":-1e30,\"nonce\":\"ht2\","
        "\"sig\":\"0000000000000000000000000000000000000000000000000000000000000000\"}";
    cJSON *jnt = cJSON_Parse(neg_huge_ts_json);
    ASSERT_TRUE(jnt != NULL, "p1_6 parse neg huge ts");
    ASSERT_TRUE(!cmd_auth_verify(jnt, true, 1732950000, &err), "p1_6 neg huge ts rejected");
    ASSERT_TRUE(err && strcmp(err, "auth_expired") == 0, "p1_6 neg huge ts err");
    cJSON_Delete(jnt);
}

int main(void)
{
    test_cache_basic_and_nor_bitclear();
    test_cache_wraparound_and_cold_boot_recovery();
    test_cache_exact_full_ring_cold_boot();
    test_nvs_wear_protection_and_factory_reset();
    test_modbus_crc16_vectors();
    test_cache_two_phase_power_loss_all_offsets();
    test_syslog_v2_sector_boundary_wrap_and_reverse_read();
    test_async_syslog_queue_drop_and_flush();
    test_cache_v3_compact_capacity_and_batch_fifo();
    test_cache_v2_to_v3_upgrade_and_pending_verify_guard();
    test_cache_partial_ack_then_wraparound_power_loss();
    test_modbus_read_registers_frames();
    test_dual_flash_mutex_atomics_and_syslog_flush_boundaries();
    test_net_mqtt_puback_ring_concurrency_and_wrap();
    test_modbus_offline_backoff_and_recovery();
    test_net_config_atomic_blob_and_isolation();
    test_ble_prov_core_json_wpa_uri_mtu_and_sched();
    test_prov_txn_state_machine_and_mutex();
    test_v15_storage_corrupt_slot_head_mid_and_seq_wrap();
    test_v15_cmd_auth_real_c_hmac_dup_keys_and_boot_id();
    test_v15_gw_net_v2_v1_compat_and_mqtt_cred_merge();
    test_v15_modbus_write_exception_and_backoff_relay_sync();
    test_v15_audit_p0_cache_drain_and_p1_auth_bounds();

    if (s_failures != 0) {
        fprintf(stderr, "Host C suite failed with %d failure(s).\n", s_failures);
        return 1;
    }
    printf("Host C suite: all 23 test groups PASSED.\n");
    return 0;
}
