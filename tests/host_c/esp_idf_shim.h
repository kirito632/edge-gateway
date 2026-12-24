#ifndef ESP_IDF_SHIM_H
#define ESP_IDF_SHIM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- esp_err.h ---- */
typedef int32_t esp_err_t;

#define ESP_OK                    0
#define ESP_FAIL                 -1
#define ESP_ERR_NO_MEM            0x101
#define ESP_ERR_INVALID_ARG       0x102
#define ESP_ERR_INVALID_STATE     0x103
#define ESP_ERR_INVALID_SIZE      0x104
#define ESP_ERR_NOT_FOUND         0x105
#define ESP_ERR_NOT_SUPPORTED     0x106
#define ESP_ERR_TIMEOUT           0x107
#define ESP_ERR_INVALID_RESPONSE  0x108
#define ESP_ERR_INVALID_CRC       0x109

#define ESP_ERR_NVS_BASE                0x1100
#define ESP_ERR_NVS_NOT_FOUND           (ESP_ERR_NVS_BASE + 0x02)
#define ESP_ERR_NVS_INVALID_LENGTH      (ESP_ERR_NVS_BASE + 0x05)
#define ESP_ERR_NVS_NO_FREE_PAGES       (ESP_ERR_NVS_BASE + 0x0D)
#define ESP_ERR_NVS_NEW_VERSION_FOUND   (ESP_ERR_NVS_BASE + 0x10)

const char *esp_err_to_name(esp_err_t code);

/* ---- esp_log.h ---- */
#define ESP_LOGE(tag, fmt, ...) ((void)(tag))
#define ESP_LOGW(tag, fmt, ...) ((void)(tag))
#define ESP_LOGI(tag, fmt, ...) ((void)(tag))
#define ESP_LOGD(tag, fmt, ...) ((void)(tag))

/* ---- esp_partition.h ---- */
typedef enum {
    ESP_PARTITION_TYPE_APP  = 0x00,
    ESP_PARTITION_TYPE_DATA = 0x01,
} esp_partition_type_t;

typedef struct {
    esp_partition_type_t type;
    uint8_t              subtype;
    uint32_t             address;
    uint32_t             size;
    char                 label[17];
} esp_partition_t;

const esp_partition_t *esp_partition_find_first(esp_partition_type_t type,
                                                uint8_t subtype,
                                                const char *label);
esp_err_t esp_partition_read(const esp_partition_t *partition,
                             size_t src_offset,
                             void *dst,
                             size_t size);
esp_err_t esp_partition_write(const esp_partition_t *partition,
                              size_t dst_offset,
                              const void *src,
                              size_t size);
esp_err_t esp_partition_erase_range(const esp_partition_t *partition,
                                    size_t offset,
                                    size_t size);

/* ---- esp_rom_crc.h ---- */
uint32_t esp_rom_crc32_le(uint32_t crc, const uint8_t *buf, uint32_t len);

/* ---- esp_timer.h & esp_random.h ---- */
int64_t  esp_timer_get_time(void);
uint32_t esp_random(void);

/* ---- FreeRTOS ---- */
typedef uint32_t TickType_t;
typedef int32_t  BaseType_t;
typedef uint32_t UBaseType_t;
typedef void    *SemaphoreHandle_t;
typedef void    *QueueHandle_t;
typedef void    *TaskHandle_t;
typedef void   (*TaskFunction_t)(void *);

#define portMAX_DELAY    ((TickType_t)0xFFFFFFFFUL)
#define pdTRUE           1
#define pdFALSE          0
#define pdPASS           1
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))

SemaphoreHandle_t xSemaphoreCreateMutex(void);
SemaphoreHandle_t xSemaphoreCreateBinary(void);
BaseType_t        xSemaphoreTake(SemaphoreHandle_t sem, TickType_t ticks);
BaseType_t        xSemaphoreGive(SemaphoreHandle_t sem);
QueueHandle_t     xQueueCreate(UBaseType_t uxQueueLength, UBaseType_t uxItemSize);
BaseType_t        xQueueSend(QueueHandle_t xQueue, const void *pvItemToQueue, TickType_t xTicksToWait);
BaseType_t        xQueueReceive(QueueHandle_t xQueue, void *pvBuffer, TickType_t xTicksToWait);
UBaseType_t       uxQueueMessagesWaiting(QueueHandle_t xQueue);
BaseType_t        xTaskCreatePinnedToCore(TaskFunction_t pxTaskCode, const char *pcName,
                                          uint32_t usStackDepth, void *pvParameters,
                                          UBaseType_t uxPriority, TaskHandle_t *pxCreatedTask,
                                          BaseType_t xCoreID);
void              vTaskDelay(TickType_t ticks);
void              vTaskDelete(TaskHandle_t xTaskToDelete);

/* ---- esp_task_wdt.h ---- */
esp_err_t esp_task_wdt_add(TaskHandle_t task_handle);
esp_err_t esp_task_wdt_reset(void);
esp_err_t esp_task_wdt_delete(TaskHandle_t task_handle);

/* ---- esp_ota_ops.h ---- */
typedef enum {
    ESP_OTA_IMG_NEW             = 0x0U,
    ESP_OTA_IMG_PENDING_VERIFY  = 0x1U,
    ESP_OTA_IMG_VALID           = 0x2U,
    ESP_OTA_IMG_INVALID         = 0x3U,
    ESP_OTA_IMG_ABORTED         = 0x4U,
    ESP_OTA_IMG_UNDEFINED       = 0xFFFFFFFFU,
} esp_ota_img_states_t;

const esp_partition_t *esp_ota_get_running_partition(void);
esp_err_t esp_ota_get_state_partition(const esp_partition_t *partition, esp_ota_img_states_t *ota_state);

/* ---- NVS ---- */
typedef uint32_t nvs_handle_t;
typedef enum {
    NVS_READONLY  = 0,
    NVS_READWRITE = 1,
} nvs_open_mode_t;

esp_err_t nvs_flash_init(void);
esp_err_t nvs_flash_erase(void);
esp_err_t nvs_open(const char *namespace_name, nvs_open_mode_t open_mode, nvs_handle_t *out_handle);
void      nvs_close(nvs_handle_t handle);
esp_err_t nvs_get_u32(nvs_handle_t handle, const char *key, uint32_t *out_value);
esp_err_t nvs_set_u32(nvs_handle_t handle, const char *key, uint32_t value);
esp_err_t nvs_get_u8(nvs_handle_t handle, const char *key, uint8_t *out_value);
esp_err_t nvs_set_u8(nvs_handle_t handle, const char *key, uint8_t value);
esp_err_t nvs_get_blob(nvs_handle_t handle, const char *key, void *out_value, size_t *length);
esp_err_t nvs_set_blob(nvs_handle_t handle, const char *key, const void *value, size_t length);
esp_err_t nvs_get_str(nvs_handle_t handle, const char *key, char *out_value, size_t *length);
esp_err_t nvs_set_str(nvs_handle_t handle, const char *key, const char *value);
esp_err_t nvs_commit(nvs_handle_t handle);
esp_err_t nvs_erase_all(nvs_handle_t handle);

/* ---- sdkconfig defaults for host C tests ---- */
#ifndef CONFIG_GATEWAY_CMD_AUTH_WINDOW_S
#define CONFIG_GATEWAY_CMD_AUTH_WINDOW_S 300
#endif

/* ---- mbedtls/md.h (SHA-256 + HMAC-SHA256 shim for cmd_auth.c) ---- */
typedef enum {
    MBEDTLS_MD_NONE   = 0,
    MBEDTLS_MD_SHA256 = 4,
} mbedtls_md_type_t;

typedef struct {
    mbedtls_md_type_t type;
} mbedtls_md_info_t;

const mbedtls_md_info_t *mbedtls_md_info_from_type(mbedtls_md_type_t md_type);
int mbedtls_md_hmac(const mbedtls_md_info_t *md_info,
                    const unsigned char *key,
                    size_t keylen,
                    const unsigned char *input,
                    size_t ilen,
                    unsigned char *output);

/* ---- driver/uart.h (minimal stubs for modbus_rtu.c) ---- */
typedef int uart_port_t;
#define UART_NUM_1               1
#define UART_DATA_8_BITS         3
#define UART_PARITY_DISABLE      0
#define UART_STOP_BITS_1         1
#define UART_HW_FLOWCTRL_DISABLE 0
#define UART_SCLK_DEFAULT         0
#define UART_PIN_NO_CHANGE        (-1)
#define UART_MODE_RS485_HALF_DUPLEX 1

typedef int uart_mode_t;

typedef struct {
    int baud_rate;
    int data_bits;
    int parity;
    int stop_bits;
    int flow_ctrl;
    int source_clk;
} uart_config_t;

esp_err_t uart_param_config(uart_port_t uart_num, const uart_config_t *uart_config);
esp_err_t uart_set_pin(uart_port_t uart_num, int tx_io_num, int rx_io_num, int rts_io_num, int cts_io_num);
esp_err_t uart_set_mode(uart_port_t uart_num, uart_mode_t mode);
esp_err_t uart_driver_install(uart_port_t uart_num, int rx_buffer_size, int tx_buffer_size,
                              int queue_size, void *uart_queue, int intr_alloc_flags);
esp_err_t uart_flush_input(uart_port_t uart_num);
int       uart_write_bytes(uart_port_t uart_num, const void *src, size_t size);
esp_err_t uart_wait_tx_done(uart_port_t uart_num, TickType_t ticks_to_wait);
int       uart_read_bytes(uart_port_t uart_num, void *buf, uint32_t length, TickType_t ticks_to_wait);

/* ---- Host test control helpers ---- */
#define SHIM_CACHE_SIZE   (1024U * 1024U)
#define SHIM_SYSLOG_SIZE  (1024U * 1024U)
#define SHIM_SECTOR_SIZE  4096U

void     shim_reset_all(void);
void     shim_set_time_ms(uint32_t ms);
void     shim_advance_time_ms(uint32_t delta_ms);
uint32_t shim_nor_illegal_write_count(void);
uint32_t shim_flash_erase_count(void);
uint32_t shim_nvs_commit_count(void);
uint8_t *shim_get_cache_mem(void);
uint8_t *shim_get_syslog_mem(void);
void     shim_set_ota_pending_verify(bool pending);
void     shim_uart_set_rx(const uint8_t *data, size_t len);
uint32_t shim_uart_tx_count(void);
void     shim_uart_reset(void);

#ifdef __cplusplus
}
#endif

#endif /* ESP_IDF_SHIM_H */
