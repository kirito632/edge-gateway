#include "modbus_rtu.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include <math.h>
#include <stdatomic.h>
#include <string.h>

#ifndef CONFIG_GATEWAY_RS485_DE_PIN
#define CONFIG_GATEWAY_RS485_DE_PIN (-1)
#endif

#define MODBUS_BUS_LOCK_TIMEOUT_MS   1000U
#define MODBUS_OFFLINE_ERR_THRESHOLD 5U
#define MODBUS_BACKOFF_MIN_CYCLES    2U
#define MODBUS_BACKOFF_MAX_CYCLES    16U

static const char *TAG = "modbus_rtu";
static int s_uart_num = UART_NUM_1;
static _Atomic bool s_relay_desired = false;
static _Atomic bool s_relay_synced  = true;
static SemaphoreHandle_t s_bus_mutex = NULL;

/* Precomputed Modbus CRC-16 (polynomial 0x8005, reflected 0xA001) lookup tables */
static const uint8_t s_crc_hi[256] = {
    0x00, 0xC1, 0x81, 0x40, 0x01, 0xC0, 0x80, 0x41, 0x01, 0xC0,
    0x80, 0x41, 0x00, 0xC1, 0x81, 0x40, 0x01, 0xC0, 0x80, 0x41,
    0x00, 0xC1, 0x81, 0x40, 0x00, 0xC1, 0x81, 0x40, 0x01, 0xC0,
    0x80, 0x41, 0x01, 0xC0, 0x80, 0x41, 0x00, 0xC1, 0x81, 0x40,
    0x00, 0xC1, 0x81, 0x40, 0x01, 0xC0, 0x80, 0x41, 0x00, 0xC1,
    0x81, 0x40, 0x01, 0xC0, 0x80, 0x41, 0x01, 0xC0, 0x80, 0x41,
    0x00, 0xC1, 0x81, 0x40, 0x01, 0xC0, 0x80, 0x41, 0x00, 0xC1,
    0x81, 0x40, 0x00, 0xC1, 0x81, 0x40, 0x01, 0xC0, 0x80, 0x41,
    0x00, 0xC1, 0x81, 0x40, 0x01, 0xC0, 0x80, 0x41, 0x01, 0xC0,
    0x80, 0x41, 0x00, 0xC1, 0x81, 0x40, 0x00, 0xC1, 0x81, 0x40,
    0x01, 0xC0, 0x80, 0x41, 0x01, 0xC0, 0x80, 0x41, 0x00, 0xC1,
    0x81, 0x40, 0x01, 0xC0, 0x80, 0x41, 0x00, 0xC1, 0x81, 0x40,
    0x00, 0xC1, 0x81, 0x40, 0x01, 0xC0, 0x80, 0x41, 0x01, 0xC0,
    0x80, 0x41, 0x00, 0xC1, 0x81, 0x40, 0x00, 0xC1, 0x81, 0x40,
    0x01, 0xC0, 0x80, 0x41, 0x00, 0xC1, 0x81, 0x40, 0x01, 0xC0,
    0x80, 0x41, 0x01, 0xC0, 0x80, 0x41, 0x00, 0xC1, 0x81, 0x40,
    0x00, 0xC1, 0x81, 0x40, 0x01, 0xC0, 0x80, 0x41, 0x01, 0xC0,
    0x80, 0x41, 0x00, 0xC1, 0x81, 0x40, 0x01, 0xC0, 0x80, 0x41,
    0x00, 0xC1, 0x81, 0x40, 0x00, 0xC1, 0x81, 0x40, 0x01, 0xC0,
    0x80, 0x41, 0x00, 0xC1, 0x81, 0x40, 0x01, 0xC0, 0x80, 0x41,
    0x01, 0xC0, 0x80, 0x41, 0x00, 0xC1, 0x81, 0x40, 0x01, 0xC0,
    0x80, 0x41, 0x00, 0xC1, 0x81, 0x40, 0x00, 0xC1, 0x81, 0x40,
    0x01, 0xC0, 0x80, 0x41, 0x01, 0xC0, 0x80, 0x41, 0x00, 0xC1,
    0x81, 0x40, 0x00, 0xC1, 0x81, 0x40, 0x01, 0xC0, 0x80, 0x41,
    0x00, 0xC1, 0x81, 0x40, 0x01, 0xC0, 0x80, 0x41, 0x01, 0xC0,
    0x80, 0x41, 0x00, 0xC1, 0x81, 0x40
};

static const uint8_t s_crc_lo[256] = {
    0x00, 0xC0, 0xC1, 0x01, 0xC3, 0x03, 0x02, 0xC2, 0xC6, 0x06,
    0x07, 0xC7, 0x05, 0xC5, 0xC4, 0x04, 0xCC, 0x0C, 0x0D, 0xCD,
    0x0F, 0xCF, 0xCE, 0x0E, 0x0A, 0xCA, 0xCB, 0x0B, 0xC9, 0x09,
    0x08, 0xC8, 0xD8, 0x18, 0x19, 0xD9, 0x1B, 0xDB, 0xDA, 0x1A,
    0x1E, 0xDE, 0xDF, 0x1F, 0xDD, 0x1D, 0x1C, 0xDC, 0x14, 0xD4,
    0xD5, 0x15, 0xD7, 0x17, 0x16, 0xD6, 0xD2, 0x12, 0x13, 0xD3,
    0x11, 0xD1, 0xD0, 0x10, 0xF0, 0x30, 0x31, 0xF1, 0x33, 0xF3,
    0xF2, 0x32, 0x36, 0xF6, 0xF7, 0x37, 0xF5, 0x35, 0x34, 0xF4,
    0x3C, 0xFC, 0xFD, 0x3D, 0xFF, 0x3F, 0x3E, 0xFE, 0xFA, 0x3A,
    0x3B, 0xFB, 0x39, 0xF9, 0xF8, 0x38, 0x28, 0xE8, 0xE9, 0x29,
    0xEB, 0x2B, 0x2A, 0xEA, 0xEE, 0x2E, 0x2F, 0xEF, 0x2D, 0xED,
    0xEC, 0x2C, 0xE4, 0x24, 0x25, 0xE5, 0x27, 0xE7, 0xE6, 0x26,
    0x22, 0xE2, 0xE3, 0x23, 0xE1, 0x21, 0x20, 0xE0, 0xA0, 0x60,
    0x61, 0xA1, 0x63, 0xA3, 0xA2, 0x62, 0x66, 0xA6, 0xA7, 0x67,
    0xA5, 0x65, 0x64, 0xA4, 0x6C, 0xAC, 0xAD, 0x6D, 0xAF, 0x6F,
    0x6E, 0xAE, 0xAA, 0x6A, 0x6B, 0xAB, 0x69, 0xA9, 0xA8, 0x68,
    0x78, 0xB8, 0xB9, 0x79, 0xBB, 0x7B, 0x7A, 0xBA, 0xBE, 0x7E,
    0x7F, 0xBF, 0x7D, 0xBD, 0xBC, 0x7C, 0xB4, 0x74, 0x75, 0xB5,
    0x77, 0xB7, 0xB6, 0x76, 0x72, 0xB2, 0xB3, 0x73, 0xB1, 0x71,
    0x70, 0xB0, 0x50, 0x90, 0x91, 0x51, 0x93, 0x53, 0x52, 0x92,
    0x96, 0x56, 0x57, 0x97, 0x55, 0x95, 0x94, 0x54, 0x9C, 0x5C,
    0x5D, 0x9D, 0x5F, 0x9F, 0x9E, 0x5E, 0x5A, 0x9A, 0x9B, 0x5B,
    0x99, 0x59, 0x58, 0x98, 0x88, 0x48, 0x49, 0x89, 0x4B, 0x8B,
    0x8A, 0x4A, 0x4E, 0x8E, 0x8F, 0x4F, 0x8D, 0x4D, 0x4C, 0x8C,
    0x44, 0x84, 0x85, 0x45, 0x87, 0x47, 0x46, 0x86, 0x82, 0x42,
    0x43, 0x83, 0x41, 0x81, 0x80, 0x40
};

static modbus_dev_t s_dev_list[] = {
    { .dev_addr = 0x01, .func = 0x03, .reg_start = 0x0001, .reg_num = 2 }, /* Temp & Humidity */
    { .dev_addr = 0x02, .func = 0x03, .reg_start = 0x0002, .reg_num = 2 }, /* Light Lux */
};

#define MODBUS_DEV_COUNT (sizeof(s_dev_list) / sizeof(s_dev_list[0]))

typedef struct {
    uint8_t skip_remaining; /* Remaining poll cycles to skip before next probe */
    uint8_t backoff_cycles; /* Current exponential backoff interval in cycles */
} modbus_backoff_state_t;

static modbus_backoff_state_t s_dev_backoff[MODBUS_DEV_COUNT];

uint16_t modbus_crc16(const uint8_t *data, size_t len)
{
    uint8_t crc_hi = 0xFF;
    uint8_t crc_lo = 0xFF;
    while (len--) {
        uint8_t index = crc_lo ^ *data++;
        crc_lo = crc_hi ^ s_crc_hi[index];
        crc_hi = s_crc_lo[index];
    }
    return ((uint16_t)crc_hi << 8) | crc_lo;
}

esp_err_t modbus_rtu_init(int uart_num, int tx_pin, int rx_pin, int baud_rate)
{
    s_uart_num      = uart_num;
    atomic_store_explicit(&s_relay_desired, false, memory_order_release);
    atomic_store_explicit(&s_relay_synced, true, memory_order_release);
    for (size_t i = 0; i < MODBUS_DEV_COUNT; i++) {
        s_dev_list[i].err_cnt = 0;
        s_dev_list[i].online  = false;
        s_dev_list[i].val1    = 0.0f;
        s_dev_list[i].val2    = 0.0f;
        s_dev_backoff[i].skip_remaining = 0U;
        s_dev_backoff[i].backoff_cycles = 0U;
    }
    if (!s_bus_mutex) {
        s_bus_mutex = xSemaphoreCreateMutex();
        if (!s_bus_mutex) {
            return ESP_ERR_NO_MEM;
        }
    }
#if defined(CONFIG_GATEWAY_SIMULATE_SENSOR) || defined(SIMULATE_SENSOR)
    (void)tx_pin;
    (void)rx_pin;
    (void)baud_rate;
    ESP_LOGI(TAG, "SIMULATE_SENSOR enabled: using virtual Modbus RTU sensor generator");
    return ESP_OK;
#else
    const uart_config_t uart_cfg = {
        .baud_rate = baud_rate,
        .data_bits = UART_DATA_8_BITS,
        .parity    = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };

    esp_err_t err = uart_driver_install(s_uart_num, 256, 0, 0, NULL, 0);
    if (err != ESP_OK) return err;

    err = uart_param_config(s_uart_num, &uart_cfg);
    if (err != ESP_OK) return err;

    int rts_pin = (CONFIG_GATEWAY_RS485_DE_PIN >= 0) ? CONFIG_GATEWAY_RS485_DE_PIN : UART_PIN_NO_CHANGE;
    err = uart_set_pin(s_uart_num, tx_pin, rx_pin, rts_pin, UART_PIN_NO_CHANGE);
    if (err != ESP_OK) return err;

    if (CONFIG_GATEWAY_RS485_DE_PIN >= 0) {
        err = uart_set_mode(s_uart_num, UART_MODE_RS485_HALF_DUPLEX);
        if (err != ESP_OK) return err;
    }

    ESP_LOGI(TAG, "Modbus RTU initialized on UART%d (TX=%d, RX=%d, DE=%d, baud=%d)",
             s_uart_num, tx_pin, rx_pin, CONFIG_GATEWAY_RS485_DE_PIN, baud_rate);
    return ESP_OK;
#endif
}

esp_err_t modbus_read_registers(uint8_t addr, uint8_t func, uint16_t reg_start,
                                uint16_t reg_cnt, uint16_t *out_regs)
{
    if (!out_regs || reg_cnt == 0 || reg_cnt > 16) {
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t tx[8];
    tx[0] = addr;
    tx[1] = func;
    tx[2] = (reg_start >> 8) & 0xFF;
    tx[3] = reg_start & 0xFF;
    tx[4] = (reg_cnt >> 8) & 0xFF;
    tx[5] = reg_cnt & 0xFF;

    uint16_t crc = modbus_crc16(tx, 6);
    tx[6] = crc & 0xFF;
    tx[7] = (crc >> 8) & 0xFF;

    if (s_bus_mutex && xSemaphoreTake(s_bus_mutex, pdMS_TO_TICKS(MODBUS_BUS_LOCK_TIMEOUT_MS)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    esp_err_t err = ESP_OK;
    uart_flush_input(s_uart_num);
    uart_write_bytes(s_uart_num, tx, sizeof(tx));
    uart_wait_tx_done(s_uart_num, pdMS_TO_TICKS(100));

    /* Read 3-byte header first so 5-byte exception frames (func | 0x80) fail fast */
    uint8_t rx[64] = {0};
    int hdr_len = uart_read_bytes(s_uart_num, rx, 3, pdMS_TO_TICKS(300));
    if (hdr_len != 3) {
        err = ESP_ERR_TIMEOUT;
        goto unlock;
    }
    if (rx[0] != addr) {
        err = ESP_ERR_INVALID_RESPONSE;
        goto unlock;
    }
    if (rx[1] == (uint8_t)(func | 0x80U)) {
        int crc_tail = uart_read_bytes(s_uart_num, rx + 3, 2, pdMS_TO_TICKS(50));
        if (crc_tail == 2) {
            uint16_t crc_calc = modbus_crc16(rx, 3);
            uint16_t crc_recv = (uint16_t)rx[3] | ((uint16_t)rx[4] << 8);
            if (crc_calc != crc_recv) {
                err = ESP_ERR_INVALID_CRC;
                goto unlock;
            }
        }
        ESP_LOGW(TAG, "Modbus 0x%02X exception response: addr=0x%02X code=0x%02X",
                 func, addr, rx[2]);
        err = ESP_ERR_INVALID_RESPONSE;
        goto unlock;
    }
    if (rx[1] != func || rx[2] != (uint8_t)(reg_cnt * 2U)) {
        err = ESP_ERR_INVALID_RESPONSE;
        goto unlock;
    }

    int remain_len = (int)(reg_cnt * 2U + 2U);
    int tail_len = uart_read_bytes(s_uart_num, rx + 3, (uint32_t)remain_len, pdMS_TO_TICKS(300));
    if (tail_len != remain_len) {
        err = ESP_ERR_TIMEOUT;
        goto unlock;
    }

    int rx_len = 3 + tail_len;
    uint16_t crc_calc = modbus_crc16(rx, (size_t)(rx_len - 2));
    uint16_t crc_recv = (uint16_t)rx[rx_len - 2] | ((uint16_t)rx[rx_len - 1] << 8);
    if (crc_calc != crc_recv) {
        err = ESP_ERR_INVALID_CRC;
        goto unlock;
    }

    for (uint16_t i = 0; i < reg_cnt; i++) {
        out_regs[i] = ((uint16_t)rx[3 + i * 2] << 8) | rx[4 + i * 2];
    }

unlock:
    if (s_bus_mutex) {
        xSemaphoreGive(s_bus_mutex);
    }
    return err;
}

#if !defined(CONFIG_GATEWAY_SIMULATE_SENSOR) && !defined(SIMULATE_SENSOR)
/* Caller MUST hold s_bus_mutex (when non-NULL). */
static esp_err_t modbus_write_single_register_locked(uint8_t addr, uint16_t reg_addr, uint16_t value)
{
    uint8_t tx[8];
    tx[0] = addr;
    tx[1] = 0x06;
    tx[2] = (reg_addr >> 8) & 0xFF;
    tx[3] = reg_addr & 0xFF;
    tx[4] = (value >> 8) & 0xFF;
    tx[5] = value & 0xFF;

    uint16_t crc = modbus_crc16(tx, 6);
    tx[6] = crc & 0xFF;
    tx[7] = (crc >> 8) & 0xFF;

    uart_flush_input(s_uart_num);
    uart_write_bytes(s_uart_num, tx, sizeof(tx));
    uart_wait_tx_done(s_uart_num, pdMS_TO_TICKS(100));

    /* Two-stage read: 3-byte header first so 5-byte 0x86 exception frames fail fast */
    uint8_t rx[16] = {0};
    int hdr_len = uart_read_bytes(s_uart_num, rx, 3, pdMS_TO_TICKS(300));
    if (hdr_len != 3) {
        return ESP_ERR_TIMEOUT;
    }
    if (rx[0] != addr) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (rx[1] == (uint8_t)(0x06U | 0x80U)) {
        int crc_tail = uart_read_bytes(s_uart_num, rx + 3, 2, pdMS_TO_TICKS(50));
        if (crc_tail == 2) {
            uint16_t crc_calc = modbus_crc16(rx, 3);
            uint16_t crc_recv = (uint16_t)rx[3] | ((uint16_t)rx[4] << 8);
            if (crc_calc != crc_recv) {
                return ESP_ERR_INVALID_CRC;
            }
        }
        ESP_LOGW(TAG, "Modbus 0x06 exception response: addr=0x%02X code=0x%02X", addr, rx[2]);
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (rx[1] != 0x06U) {
        return ESP_ERR_INVALID_RESPONSE;
    }

    int tail_len = uart_read_bytes(s_uart_num, rx + 3, 5, pdMS_TO_TICKS(300));
    if (tail_len != 5) {
        return ESP_ERR_TIMEOUT;
    }

    uint16_t crc_calc = modbus_crc16(rx, 6);
    uint16_t crc_recv = (uint16_t)rx[6] | ((uint16_t)rx[7] << 8);
    if (crc_calc != crc_recv) {
        return ESP_ERR_INVALID_CRC;
    }
    if (memcmp(tx, rx, 6) != 0) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    return ESP_OK;
}

static esp_err_t modbus_sync_desired_relay_if_needed(void)
{
    if (atomic_load_explicit(&s_relay_synced, memory_order_acquire)) {
        return ESP_OK;
    }
    if (s_bus_mutex && xSemaphoreTake(s_bus_mutex, pdMS_TO_TICKS(MODBUS_BUS_LOCK_TIMEOUT_MS)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    esp_err_t err = ESP_OK;
    /* Re-check under s_bus_mutex to eliminate cross-core TOCTOU with Core 0 set_relay */
    if (!atomic_load_explicit(&s_relay_synced, memory_order_acquire)) {
        bool desired = atomic_load_explicit(&s_relay_desired, memory_order_acquire);
        err = modbus_write_single_register_locked(MODBUS_RELAY_SLAVE_ADDR,
                                                  MODBUS_RELAY_REG_ADDR,
                                                  desired ? 1U : 0U);
        if (err == ESP_OK) {
            atomic_store_explicit(&s_relay_synced, true, memory_order_release);
        }
    }

    if (s_bus_mutex) {
        xSemaphoreGive(s_bus_mutex);
    }
    return err;
}
#endif

esp_err_t modbus_write_single_register(uint8_t addr, uint16_t reg_addr, uint16_t value)
{
#if defined(CONFIG_GATEWAY_SIMULATE_SENSOR) || defined(SIMULATE_SENSOR)
    uint8_t tx[8];
    tx[0] = addr;
    tx[1] = 0x06;
    tx[2] = (reg_addr >> 8) & 0xFF;
    tx[3] = reg_addr & 0xFF;
    tx[4] = (value >> 8) & 0xFF;
    tx[5] = value & 0xFF;

    uint16_t crc = modbus_crc16(tx, 6);
    tx[6] = crc & 0xFF;
    tx[7] = (crc >> 8) & 0xFF;

    bool next_state = (value != 0);
    atomic_store_explicit(&s_relay_desired, next_state, memory_order_release);
    atomic_store_explicit(&s_relay_synced, true, memory_order_release);
    ESP_LOGI(TAG, "SIM Modbus 0x06 TX: %02X %02X %02X %02X %02X %02X %02X %02X (relay=%s)",
             tx[0], tx[1], tx[2], tx[3], tx[4], tx[5], tx[6], tx[7],
             next_state ? "ON" : "OFF");
    return ESP_OK;
#else
    if (s_bus_mutex && xSemaphoreTake(s_bus_mutex, pdMS_TO_TICKS(MODBUS_BUS_LOCK_TIMEOUT_MS)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    esp_err_t err = modbus_write_single_register_locked(addr, reg_addr, value);
    if (err == ESP_OK) {
        atomic_store_explicit(&s_relay_desired, (value != 0), memory_order_release);
        atomic_store_explicit(&s_relay_synced, true, memory_order_release);
    }

    if (s_bus_mutex) {
        xSemaphoreGive(s_bus_mutex);
    }
    return err;
#endif
}

void modbus_set_desired_relay_state(bool on)
{
#if defined(CONFIG_GATEWAY_SIMULATE_SENSOR) || defined(SIMULATE_SENSOR)
    (void)modbus_write_single_register(MODBUS_RELAY_SLAVE_ADDR,
                                       MODBUS_RELAY_REG_ADDR,
                                       on ? 1U : 0U);
#else
    if (s_bus_mutex && xSemaphoreTake(s_bus_mutex, pdMS_TO_TICKS(MODBUS_BUS_LOCK_TIMEOUT_MS)) != pdTRUE) {
        /* Even on bus lock timeout, record desired state so poll loop retries later */
        atomic_store_explicit(&s_relay_desired, on, memory_order_release);
        atomic_store_explicit(&s_relay_synced, false, memory_order_release);
        return;
    }

    atomic_store_explicit(&s_relay_desired, on, memory_order_release);
    atomic_store_explicit(&s_relay_synced, false, memory_order_release);
    if (modbus_write_single_register_locked(MODBUS_RELAY_SLAVE_ADDR,
                                            MODBUS_RELAY_REG_ADDR,
                                            on ? 1U : 0U) == ESP_OK) {
        atomic_store_explicit(&s_relay_synced, true, memory_order_release);
    }

    if (s_bus_mutex) {
        xSemaphoreGive(s_bus_mutex);
    }
#endif
}

bool modbus_is_relay_synced(void)
{
    return atomic_load_explicit(&s_relay_synced, memory_order_acquire);
}

bool modbus_get_relay_state(void)
{
    return atomic_load_explicit(&s_relay_desired, memory_order_acquire);
}

uint8_t modbus_get_quality_mask(void)
{
    uint8_t mask = 0;
    size_t dev_cnt = sizeof(s_dev_list) / sizeof(s_dev_list[0]);
    for (size_t i = 0; i < dev_cnt && i < 8U; i++) {
        if (s_dev_list[i].online) {
            mask |= (uint8_t)(1U << i);
        }
    }
    return mask;
}

void modbus_poll_all(gateway_telemetry_t *out_telemetry)
{
#if defined(CONFIG_GATEWAY_SIMULATE_SENSOR) || defined(SIMULATE_SENSOR)
    static uint32_t s_sim_tick = 0;
    s_sim_tick++;

    double phase = (double)s_sim_tick * 0.15;
    float jitter_t = ((int32_t)(esp_random() % 7) - 3) * 0.1f;
    float jitter_h = ((int32_t)(esp_random() % 9) - 4) * 0.1f;
    float jitter_l = ((int32_t)(esp_random() % 21) - 10) * 1.0f;

    float temp  = 25.0f + 3.2f * (float)sin(phase) + jitter_t;
    float humi  = 56.0f + 7.5f * (float)cos(phase * 0.7) + jitter_h;
    float light = 480.0f + 260.0f * (float)sin(phase * 0.45) + jitter_l;
    if (light < 20.0f) light = 20.0f;

    s_dev_list[0].online  = true;
    s_dev_list[0].err_cnt = 0;
    s_dev_list[0].val1    = temp;
    s_dev_list[0].val2    = humi;

    s_dev_list[1].online  = true;
    s_dev_list[1].err_cnt = 0;
    s_dev_list[1].val1    = light;

    if (out_telemetry) {
        out_telemetry->temperature  = temp;
        out_telemetry->humidity     = humi;
        out_telemetry->light_lux    = light;
        out_telemetry->timestamp_ms = (uint32_t)(esp_timer_get_time() / 1000ULL);
        out_telemetry->quality_mask = modbus_get_quality_mask();
    }
#else
    uint16_t regs[8] = {0};
    size_t dev_cnt = MODBUS_DEV_COUNT;

    for (size_t i = 0; i < dev_cnt; i++) {
        modbus_dev_t *dev = &s_dev_list[i];
        modbus_backoff_state_t *bo = &s_dev_backoff[i];

        if (bo->skip_remaining > 0U) {
            bo->skip_remaining--;
            continue;
        }

        if (i == 0 && !atomic_load_explicit(&s_relay_synced, memory_order_acquire)) {
            if (modbus_sync_desired_relay_if_needed() != ESP_OK) {
                if (dev->err_cnt < UINT16_MAX) {
                    dev->err_cnt++;
                }
                if (dev->err_cnt >= MODBUS_OFFLINE_ERR_THRESHOLD) {
                    dev->online = false;
                    if (bo->backoff_cycles == 0U) {
                        bo->backoff_cycles = MODBUS_BACKOFF_MIN_CYCLES;
                    } else if (bo->backoff_cycles < MODBUS_BACKOFF_MAX_CYCLES) {
                        uint8_t next = (uint8_t)(bo->backoff_cycles * 2U);
                        bo->backoff_cycles = (next > MODBUS_BACKOFF_MAX_CYCLES)
                                                 ? MODBUS_BACKOFF_MAX_CYCLES
                                                 : next;
                    }
                    bo->skip_remaining = bo->backoff_cycles;
                }
                vTaskDelay(pdMS_TO_TICKS(10));
                continue;
            }
        }

        if (modbus_read_registers(dev->dev_addr, dev->func, dev->reg_start,
                                  dev->reg_num, regs) == ESP_OK) {
            dev->err_cnt = 0;
            dev->online = true;
            bo->skip_remaining = 0U;
            bo->backoff_cycles = 0U;
            if (dev->dev_addr == 0x01) {
                dev->val1 = regs[0] / 10.0f; /* Temperature */
                dev->val2 = regs[1] / 10.0f; /* Humidity */
            } else if (dev->dev_addr == 0x02) {
                dev->val1 = (float)(((uint32_t)regs[0] << 16) | regs[1]); /* Lux */
            }
        } else {
            if (dev->err_cnt < UINT16_MAX) {
                dev->err_cnt++;
            }
            if (dev->err_cnt >= MODBUS_OFFLINE_ERR_THRESHOLD) {
                dev->online = false;
                if (bo->backoff_cycles == 0U) {
                    bo->backoff_cycles = MODBUS_BACKOFF_MIN_CYCLES;
                } else if (bo->backoff_cycles < MODBUS_BACKOFF_MAX_CYCLES) {
                    uint8_t next = (uint8_t)(bo->backoff_cycles * 2U);
                    bo->backoff_cycles = (next > MODBUS_BACKOFF_MAX_CYCLES)
                                             ? MODBUS_BACKOFF_MAX_CYCLES
                                             : next;
                }
                bo->skip_remaining = bo->backoff_cycles;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    if (out_telemetry) {
        out_telemetry->temperature  = s_dev_list[0].val1;
        out_telemetry->humidity     = s_dev_list[0].val2;
        out_telemetry->light_lux    = s_dev_list[1].val1;
        out_telemetry->timestamp_ms = (uint32_t)(esp_timer_get_time() / 1000ULL);
        out_telemetry->quality_mask = modbus_get_quality_mask();
    }
#endif
}
