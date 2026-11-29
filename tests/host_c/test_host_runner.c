#include "esp_idf_shim.h"
#include "edge_storage.h"
#include "modbus_rtu.h"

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
    ASSERT_TRUE(expected_pending == total_slots - per_sector - 10U,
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

    /* Standard Modbus RTU Write Single Register: addr=1, func=6, reg=1, val=1 */
    const uint8_t req2[] = {0x01, 0x06, 0x00, 0x01, 0x00, 0x01};
    uint16_t crc2 = modbus_crc16(req2, sizeof(req2));
    ASSERT_EQ_U32(crc2, ref_modbus_crc16_bitwise(req2, sizeof(req2)), "0x06 matches bitwise ref");

    /* Empty & 1-byte edge cases */
    ASSERT_EQ_U32(modbus_crc16(req1, 0), 0xFFFFU, "zero-length CRC16");
    const uint8_t one = 0xAA;
    ASSERT_EQ_U32(modbus_crc16(&one, 1), ref_modbus_crc16_bitwise(&one, 1), "1-byte CRC16");
}

int main(void)
{
    test_cache_basic_and_nor_bitclear();
    test_cache_wraparound_and_cold_boot_recovery();
    test_cache_exact_full_ring_cold_boot();
    test_nvs_wear_protection_and_factory_reset();
    test_modbus_crc16_vectors();

    if (s_failures != 0) {
        fprintf(stderr, "Host C suite failed with %d failure(s).\n", s_failures);
        return 1;
    }
    printf("Host C suite: all 5 test groups PASSED.\n");
    return 0;
}
