#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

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

typedef struct {
    float temperature;
    float humidity;
    float light_lux;
    uint32_t timestamp_ms;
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
 * @brief Poll all configured Modbus slaves and populate telemetry snapshot.
 */
void modbus_poll_all(gateway_telemetry_t *out_telemetry);

#ifdef __cplusplus
}
#endif
