#include "esp_idf_shim.h"
#include "edge_storage.h"
#include "storage_internal.h"
#include "modbus_rtu.h"
#include "net_mqtt_puback_ring.h"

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
    ASSERT_EQ_U32((uint32_t)((esp_timer_get_time() - t_before) / 1000LL), 500U,
                  "5 cycles * 2 slaves * 50ms == 500ms");
    ASSERT_EQ_U32(tel.quality_mask, 0x00U, "both slaves offline after 5 failures");

    /* 2. Next 2 cycles must skip UART TX and skip 50ms inter-frame vTaskDelay */
    t_before = esp_timer_get_time();
    modbus_poll_all(&tel);
    modbus_poll_all(&tel);
    ASSERT_EQ_U32(shim_uart_tx_count(), 10U, "backoff skips UART TX for 2 cycles");
    ASSERT_EQ_U32((uint32_t)((esp_timer_get_time() - t_before) / 1000LL), 0U,
                  "backoff skips trailing 50ms vTaskDelay");

    /* 3. Cycle 8 probes both slaves again; still failing -> exponential backoff increases to 4 */
    t_before = esp_timer_get_time();
    modbus_poll_all(&tel);
    ASSERT_EQ_U32(shim_uart_tx_count(), 12U, "due probe sends 1 TX per slave");
    ASSERT_EQ_U32((uint32_t)((esp_timer_get_time() - t_before) / 1000LL), 100U,
                  "probe runs normal 50ms delay per slave");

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
    ASSERT_EQ_U32((uint32_t)((esp_timer_get_time() - t_before) / 1000LL), 50U,
                  "only 1 * 50ms delay for online slave");
    ASSERT_EQ_U32(tel.quality_mask, 0x01U, "quality_mask remains 0x01");

    /* 6. Re-initializing modbus_rtu resets online & backoff states cleanly */
    ASSERT_EQ_ERR(modbus_rtu_init(1, 17, 18, 9600), ESP_OK, "re-init resets backoff");
    shim_uart_reset();
    ASSERT_EQ_U32(modbus_get_quality_mask(), 0x00U, "re-init clears quality_mask");
    modbus_poll_all(&tel);
    ASSERT_EQ_U32(shim_uart_tx_count(), 2U, "after re-init both slaves polled immediately");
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

    if (s_failures != 0) {
        fprintf(stderr, "Host C suite failed with %d failure(s).\n", s_failures);
        return 1;
    }
    printf("Host C suite: all 15 test groups PASSED.\n");
    return 0;
}
