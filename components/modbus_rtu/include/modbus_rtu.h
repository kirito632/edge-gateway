#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MODBUS_RELAY_SLAVE_ADDR 0x01U
#define MODBUS_RELAY_REG_ADDR   0x0010U

typedef struct {
    uint8_t  dev_addr;
    uint8_t  func;
    uint16_t reg_start;
    uint16_t reg_num;
    uint16_t err_cnt;
    bool     online;
    float    val1;
    float    val2;
} modbus_dev_t;

#define MODBUS_RELAY_SLAVE_ADDR 0x01U
#define MODBUS_RELAY_REG_ADDR   0x0010U

typedef struct {
    float temperature;
    float humidity;
    float light_lux;
    uint32_t timestamp_ms;
    uint8_t  quality_mask;
} gateway_telemetry_t;

/**
 * @brief Initialize UART for RS485 Modbus RTU communication.
 */
esp_err_t modbus_rtu_init(int uart_num, int tx_pin, int rx_pin, int baud_rate);

/**
 * @brief Compute Modbus RTU CRC16 using precomputed lookup tables.
 */
uint16_t modbus_crc16(const uint8_t *data, size_t len);

/**
 * @brief Read holding/input registers from a Modbus RTU slave.
 */
esp_err_t modbus_read_registers(uint8_t addr, uint8_t func, uint16_t reg_start,
                                uint16_t reg_cnt, uint16_t *out_regs);

/**
 * @brief Write a single holding register (Modbus RTU function code 0x06).
 *        In SIMULATE_SENSOR mode, builds the CRC16 frame and updates virtual relay state.
 */
esp_err_t modbus_write_single_register(uint8_t addr, uint16_t reg_addr, uint16_t value);

/**
 * @brief Set the desired startup relay state and attempt an immediate hardware write.
 *        If the hardware write fails, desired state is preserved for NVS persistence and
 *        retried on non-backoff poll cycles of slave 0x01.
 */
void modbus_set_desired_relay_state(bool on);

/**
 * @brief Return true if hardware relay state has been synchronized with desired state.
 */
bool modbus_is_relay_synced(void);

/**
 * @brief Return the desired/confirmed relay coil/register state (0 = OFF, 1 = ON).
 */
bool modbus_get_relay_state(void);

/**
 * @brief Return sensor online bitmask (bit0=temp/humi slave, bit1=light slave).
 */
uint8_t modbus_get_quality_mask(void);

/**
 * @brief Poll all configured Modbus slaves and populate telemetry snapshot.
 */
void modbus_poll_all(gateway_telemetry_t *out_telemetry);

#ifdef __cplusplus
}
#endif
