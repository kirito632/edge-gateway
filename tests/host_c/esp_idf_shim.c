#include "esp_idf_shim.h"

#include <stdlib.h>
#include <string.h>

/* ---- Simulated NOR Flash partitions ---- */
static uint8_t s_cache_mem[SHIM_CACHE_SIZE];
static uint8_t s_syslog_mem[SHIM_SYSLOG_SIZE];

static const esp_partition_t s_cache_part = {
    .type    = ESP_PARTITION_TYPE_DATA,
    .subtype = 0x80,
    .address = 0x520000,
    .size    = SHIM_CACHE_SIZE,
    .label   = "cache",
};

static const esp_partition_t s_syslog_part = {
    .type    = ESP_PARTITION_TYPE_DATA,
    .subtype = 0x81,
    .address = 0x620000,
    .size    = SHIM_SYSLOG_SIZE,
    .label   = "syslog",
};

static uint32_t s_illegal_nor_writes = 0;
static uint32_t s_erase_count        = 0;
static uint32_t s_nvs_commits        = 0;
static int64_t  s_time_us            = 1000000LL;
static bool     s_ota_pending_verify = false;
static uint8_t  s_uart_rx_buf[256];
static size_t   s_uart_rx_len        = 0;
static size_t   s_uart_rx_pos        = 0;
static uint32_t s_uart_tx_count      = 0;

static const esp_partition_t s_ota_running_part = {
    .type    = ESP_PARTITION_TYPE_APP,
    .subtype = 0x10,
    .address = 0x20000,
    .size    = 0x280000,
    .label   = "ota_0",
};

/* ---- Simulated Mutex ---- */
typedef struct {
    bool is_binary;
    bool locked;
} shim_mutex_t;

/* ---- Simulated NVS ---- */
#define SHIM_NVS_MAX_ENTRIES 32
#define SHIM_NVS_MAX_BLOB    512
typedef enum {
    SHIM_NVS_NONE = 0,
    SHIM_NVS_U8,
    SHIM_NVS_U32,
    SHIM_NVS_BLOB,
    SHIM_NVS_STR,
} shim_nvs_type_t;

typedef struct {
    bool            used;
    char            ns[16];
    char            key[16];
    shim_nvs_type_t type;
    uint32_t        val;
    uint8_t         blob[SHIM_NVS_MAX_BLOB];
    size_t          blob_len;
} shim_nvs_entry_t;

typedef struct {
    bool            open;
    char            ns[16];
    nvs_open_mode_t mode;
} shim_nvs_handle_slot_t;

static shim_nvs_entry_t       s_nvs_entries[SHIM_NVS_MAX_ENTRIES];
static shim_nvs_handle_slot_t s_nvs_handles[8];
static bool                   s_nvs_initialized = false;

static uint8_t *resolve_part_mem(const esp_partition_t *part)
{
    if (part == &s_cache_part) {
        return s_cache_mem;
    }
    if (part == &s_syslog_part) {
        return s_syslog_mem;
    }
    return NULL;
}

const char *esp_err_to_name(esp_err_t code)
{
    switch (code) {
    case ESP_OK:                   return "ESP_OK";
    case ESP_FAIL:                 return "ESP_FAIL";
    case ESP_ERR_NO_MEM:           return "ESP_ERR_NO_MEM";
    case ESP_ERR_INVALID_ARG:      return "ESP_ERR_INVALID_ARG";
    case ESP_ERR_INVALID_STATE:    return "ESP_ERR_INVALID_STATE";
    case ESP_ERR_INVALID_SIZE:     return "ESP_ERR_INVALID_SIZE";
    case ESP_ERR_NOT_FOUND:        return "ESP_ERR_NOT_FOUND";
    case ESP_ERR_TIMEOUT:          return "ESP_ERR_TIMEOUT";
    case ESP_ERR_INVALID_RESPONSE: return "ESP_ERR_INVALID_RESPONSE";
    case ESP_ERR_INVALID_CRC:      return "ESP_ERR_INVALID_CRC";
    case ESP_ERR_NVS_NOT_FOUND:      return "ESP_ERR_NVS_NOT_FOUND";
    case ESP_ERR_NVS_INVALID_LENGTH: return "ESP_ERR_NVS_INVALID_LENGTH";
    default:                         return "ESP_ERR_UNKNOWN";
    }
}

const esp_partition_t *esp_partition_find_first(esp_partition_type_t type,
                                                uint8_t subtype,
                                                const char *label)
{
    if (type == ESP_PARTITION_TYPE_DATA && subtype == 0x80 &&
        (!label || strcmp(label, "cache") == 0)) {
        return &s_cache_part;
    }
    if (type == ESP_PARTITION_TYPE_DATA && subtype == 0x81 &&
        (!label || strcmp(label, "syslog") == 0)) {
        return &s_syslog_part;
    }
    return NULL;
}

esp_err_t esp_partition_read(const esp_partition_t *partition,
                             size_t src_offset,
                             void *dst,
                             size_t size)
{
    uint8_t *mem = resolve_part_mem(partition);
    if (!mem || !dst || src_offset + size > partition->size) {
        return ESP_ERR_INVALID_ARG;
    }
    memcpy(dst, mem + src_offset, size);
    return ESP_OK;
}

esp_err_t esp_partition_write(const esp_partition_t *partition,
                              size_t dst_offset,
                              const void *src,
                              size_t size)
{
    uint8_t *mem = resolve_part_mem(partition);
    if (!mem || !src || dst_offset + size > partition->size) {
        return ESP_ERR_INVALID_ARG;
    }
    const uint8_t *in = (const uint8_t *)src;
    for (size_t i = 0; i < size; i++) {
        uint8_t old_val = mem[dst_offset + i];
        uint8_t new_val = in[i];
        /* Enforce NOR Flash 1 -> 0 programming constraint */
        if ((uint8_t)(~old_val & new_val) != 0U) {
            s_illegal_nor_writes++;
            mem[dst_offset + i] = (uint8_t)(old_val & new_val);
            return ESP_FAIL;
        }
        mem[dst_offset + i] = (uint8_t)(old_val & new_val);
    }
    return ESP_OK;
}

esp_err_t esp_partition_erase_range(const esp_partition_t *partition,
                                    size_t offset,
                                    size_t size)
{
    uint8_t *mem = resolve_part_mem(partition);
    if (!mem || (offset % SHIM_SECTOR_SIZE) != 0 || (size % SHIM_SECTOR_SIZE) != 0 ||
        offset + size > partition->size) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(mem + offset, 0xFF, size);
    s_erase_count += (uint32_t)(size / SHIM_SECTOR_SIZE);
    return ESP_OK;
}

uint32_t esp_rom_crc32_le(uint32_t crc, const uint8_t *buf, uint32_t len)
{
    crc = ~crc;
    for (uint32_t i = 0; i < len; i++) {
        crc ^= buf[i];
        for (int b = 0; b < 8; b++) {
            uint32_t mask = (uint32_t)-(int32_t)(crc & 1U);
            crc = (crc >> 1) ^ (0xEDB88320U & mask);
        }
    }
    return ~crc;
}

int64_t esp_timer_get_time(void)
{
    return s_time_us;
}

uint32_t esp_random(void)
{
    return 0x12345678U;
}

typedef struct {
    uint8_t    *buf;
    UBaseType_t cap;
    UBaseType_t item_size;
    UBaseType_t head;
    UBaseType_t tail;
    UBaseType_t count;
} shim_queue_t;

SemaphoreHandle_t xSemaphoreCreateMutex(void)
{
    shim_mutex_t *m = (shim_mutex_t *)calloc(1, sizeof(shim_mutex_t));
    return (SemaphoreHandle_t)m;
}

SemaphoreHandle_t xSemaphoreCreateBinary(void)
{
    shim_mutex_t *m = (shim_mutex_t *)calloc(1, sizeof(shim_mutex_t));
    if (m) {
        m->is_binary = true;
        m->locked = true;
    }
    return (SemaphoreHandle_t)m;
}

BaseType_t xSemaphoreTake(SemaphoreHandle_t sem, TickType_t ticks)
{
    (void)ticks;
    shim_mutex_t *m = (shim_mutex_t *)sem;
    if (!m || m->locked) {
        return pdFALSE;
    }
    m->locked = true;
    return pdTRUE;
}

BaseType_t xSemaphoreGive(SemaphoreHandle_t sem)
{
    shim_mutex_t *m = (shim_mutex_t *)sem;
    if (!m) {
        return pdFALSE;
    }
    if (!m->is_binary && !m->locked) {
        return pdFALSE;
    }
    m->locked = false;
    return pdTRUE;
}

QueueHandle_t xQueueCreate(UBaseType_t uxQueueLength, UBaseType_t uxItemSize)
{
    if (uxQueueLength == 0 || uxItemSize == 0) {
        return NULL;
    }
    shim_queue_t *q = (shim_queue_t *)calloc(1, sizeof(shim_queue_t));
    if (!q) {
        return NULL;
    }
    q->buf = (uint8_t *)calloc(uxQueueLength, uxItemSize);
    if (!q->buf) {
        free(q);
        return NULL;
    }
    q->cap = uxQueueLength;
    q->item_size = uxItemSize;
    return (QueueHandle_t)q;
}

BaseType_t xQueueSend(QueueHandle_t xQueue, const void *pvItemToQueue, TickType_t xTicksToWait)
{
    (void)xTicksToWait;
    shim_queue_t *q = (shim_queue_t *)xQueue;
    if (!q || !pvItemToQueue || q->count >= q->cap) {
        return pdFALSE;
    }
    memcpy(q->buf + (q->tail * q->item_size), pvItemToQueue, q->item_size);
    q->tail = (q->tail + 1U) % q->cap;
    q->count++;
    return pdTRUE;
}

BaseType_t xQueueReceive(QueueHandle_t xQueue, void *pvBuffer, TickType_t xTicksToWait)
{
    (void)xTicksToWait;
    shim_queue_t *q = (shim_queue_t *)xQueue;
    if (!q || !pvBuffer || q->count == 0) {
        return pdFALSE;
    }
    memcpy(pvBuffer, q->buf + (q->head * q->item_size), q->item_size);
    q->head = (q->head + 1U) % q->cap;
    q->count--;
    return pdTRUE;
}

UBaseType_t uxQueueMessagesWaiting(QueueHandle_t xQueue)
{
    shim_queue_t *q = (shim_queue_t *)xQueue;
    return q ? q->count : 0;
}

BaseType_t xTaskCreatePinnedToCore(TaskFunction_t pxTaskCode, const char *pcName,
                                   uint32_t usStackDepth, void *pvParameters,
                                   UBaseType_t uxPriority, TaskHandle_t *pxCreatedTask,
                                   BaseType_t xCoreID)
{
    (void)pxTaskCode;
    (void)pcName;
    (void)usStackDepth;
    (void)pvParameters;
    (void)uxPriority;
    (void)xCoreID;
    if (pxCreatedTask) {
        *pxCreatedTask = NULL;
    }
    return pdPASS;
}

void vTaskDelay(TickType_t ticks)
{
    s_time_us += (int64_t)ticks * 1000LL;
}

void vTaskDelete(TaskHandle_t xTaskToDelete)
{
    (void)xTaskToDelete;
}

esp_err_t esp_task_wdt_add(TaskHandle_t task_handle)
{
    (void)task_handle;
    return ESP_OK;
}

esp_err_t esp_task_wdt_reset(void)
{
    return ESP_OK;
}

esp_err_t esp_task_wdt_delete(TaskHandle_t task_handle)
{
    (void)task_handle;
    return ESP_OK;
}

esp_err_t nvs_flash_init(void)
{
    s_nvs_initialized = true;
    return ESP_OK;
}

esp_err_t nvs_flash_erase(void)
{
    memset(s_nvs_entries, 0, sizeof(s_nvs_entries));
    memset(s_nvs_handles, 0, sizeof(s_nvs_handles));
    return ESP_OK;
}

esp_err_t nvs_open(const char *namespace_name, nvs_open_mode_t open_mode, nvs_handle_t *out_handle)
{
    if (!s_nvs_initialized || !namespace_name || !out_handle) {
        return ESP_ERR_INVALID_ARG;
    }
    if (open_mode == NVS_READONLY) {
        bool exists = false;
        for (size_t i = 0; i < SHIM_NVS_MAX_ENTRIES; i++) {
            if (s_nvs_entries[i].used && strcmp(s_nvs_entries[i].ns, namespace_name) == 0) {
                exists = true;
                break;
            }
        }
        if (!exists) {
            return ESP_ERR_NVS_NOT_FOUND;
        }
    }
    for (size_t i = 0; i < 8; i++) {
        if (!s_nvs_handles[i].open) {
            s_nvs_handles[i].open = true;
            s_nvs_handles[i].mode = open_mode;
            strncpy(s_nvs_handles[i].ns, namespace_name, sizeof(s_nvs_handles[i].ns) - 1);
            s_nvs_handles[i].ns[sizeof(s_nvs_handles[i].ns) - 1] = '\0';
            *out_handle = (nvs_handle_t)(i + 1U);
            return ESP_OK;
        }
    }
    return ESP_ERR_NO_MEM;
}

void nvs_close(nvs_handle_t handle)
{
    if (handle >= 1U && handle <= 8U) {
        s_nvs_handles[handle - 1U].open = false;
    }
}

static shim_nvs_entry_t *find_nvs_entry(nvs_handle_t handle, const char *key, bool create)
{
    if (handle < 1U || handle > 8U || !s_nvs_handles[handle - 1U].open || !key) {
        return NULL;
    }
    const char *ns = s_nvs_handles[handle - 1U].ns;
    for (size_t i = 0; i < SHIM_NVS_MAX_ENTRIES; i++) {
        if (s_nvs_entries[i].used &&
            strcmp(s_nvs_entries[i].ns, ns) == 0 &&
            strcmp(s_nvs_entries[i].key, key) == 0) {
            return &s_nvs_entries[i];
        }
    }
    if (!create || s_nvs_handles[handle - 1U].mode == NVS_READONLY) {
        return NULL;
    }
    for (size_t i = 0; i < SHIM_NVS_MAX_ENTRIES; i++) {
        if (!s_nvs_entries[i].used) {
            s_nvs_entries[i].used = true;
            strncpy(s_nvs_entries[i].ns, ns, sizeof(s_nvs_entries[i].ns) - 1);
            s_nvs_entries[i].ns[sizeof(s_nvs_entries[i].ns) - 1] = '\0';
            strncpy(s_nvs_entries[i].key, key, sizeof(s_nvs_entries[i].key) - 1);
            s_nvs_entries[i].key[sizeof(s_nvs_entries[i].key) - 1] = '\0';
            return &s_nvs_entries[i];
        }
    }
    return NULL;
}

esp_err_t nvs_get_u32(nvs_handle_t handle, const char *key, uint32_t *out_value)
{
    shim_nvs_entry_t *e = find_nvs_entry(handle, key, false);
    if (!e || e->type != SHIM_NVS_U32 || !out_value) {
        return ESP_ERR_NVS_NOT_FOUND;
    }
    *out_value = e->val;
    return ESP_OK;
}

esp_err_t nvs_set_u32(nvs_handle_t handle, const char *key, uint32_t value)
{
    shim_nvs_entry_t *e = find_nvs_entry(handle, key, true);
    if (!e) {
        return ESP_ERR_NO_MEM;
    }
    e->type = SHIM_NVS_U32;
    e->val  = value;
    return ESP_OK;
}

esp_err_t nvs_get_u8(nvs_handle_t handle, const char *key, uint8_t *out_value)
{
    shim_nvs_entry_t *e = find_nvs_entry(handle, key, false);
    if (!e || e->type != SHIM_NVS_U8 || !out_value) {
        return ESP_ERR_NVS_NOT_FOUND;
    }
    *out_value = (uint8_t)e->val;
    return ESP_OK;
}

esp_err_t nvs_set_u8(nvs_handle_t handle, const char *key, uint8_t value)
{
    shim_nvs_entry_t *e = find_nvs_entry(handle, key, true);
    if (!e) {
        return ESP_ERR_NO_MEM;
    }
    e->type = SHIM_NVS_U8;
    e->val  = value;
    return ESP_OK;
}

esp_err_t nvs_get_blob(nvs_handle_t handle, const char *key, void *out_value, size_t *length)
{
    if (!length) {
        return ESP_ERR_INVALID_ARG;
    }
    shim_nvs_entry_t *e = find_nvs_entry(handle, key, false);
    if (!e || e->type != SHIM_NVS_BLOB) {
        return ESP_ERR_NVS_NOT_FOUND;
    }
    if (!out_value) {
        *length = e->blob_len;
        return ESP_OK;
    }
    if (*length < e->blob_len) {
        *length = e->blob_len;
        return ESP_ERR_NVS_INVALID_LENGTH;
    }
    if (e->blob_len > 0U) {
        memcpy(out_value, e->blob, e->blob_len);
    }
    *length = e->blob_len;
    return ESP_OK;
}

esp_err_t nvs_set_blob(nvs_handle_t handle, const char *key, const void *value, size_t length)
{
    if (!value || length > SHIM_NVS_MAX_BLOB) {
        return ESP_ERR_INVALID_ARG;
    }
    shim_nvs_entry_t *e = find_nvs_entry(handle, key, true);
    if (!e) {
        return ESP_ERR_NO_MEM;
    }
    e->type     = SHIM_NVS_BLOB;
    e->blob_len = length;
    if (length > 0U) {
        memcpy(e->blob, value, length);
    }
    return ESP_OK;
}

esp_err_t nvs_get_str(nvs_handle_t handle, const char *key, char *out_value, size_t *length)
{
    if (!length) {
        return ESP_ERR_INVALID_ARG;
    }
    shim_nvs_entry_t *e = find_nvs_entry(handle, key, false);
    if (!e || e->type != SHIM_NVS_STR) {
        return ESP_ERR_NVS_NOT_FOUND;
    }
    if (!out_value) {
        *length = e->blob_len;
        return ESP_OK;
    }
    if (*length < e->blob_len) {
        *length = e->blob_len;
        return ESP_ERR_NVS_INVALID_LENGTH;
    }
    memcpy(out_value, e->blob, e->blob_len);
    *length = e->blob_len;
    return ESP_OK;
}

esp_err_t nvs_set_str(nvs_handle_t handle, const char *key, const char *value)
{
    if (!value) {
        return ESP_ERR_INVALID_ARG;
    }
    size_t slen = strlen(value) + 1U;
    if (slen > SHIM_NVS_MAX_BLOB) {
        return ESP_ERR_INVALID_ARG;
    }
    shim_nvs_entry_t *e = find_nvs_entry(handle, key, true);
    if (!e) {
        return ESP_ERR_NO_MEM;
    }
    e->type     = SHIM_NVS_STR;
    e->blob_len = slen;
    memcpy(e->blob, value, slen);
    return ESP_OK;
}

esp_err_t nvs_commit(nvs_handle_t handle)
{
    if (handle < 1U || handle > 8U || !s_nvs_handles[handle - 1U].open) {
        return ESP_ERR_INVALID_ARG;
    }
    s_nvs_commits++;
    return ESP_OK;
}

esp_err_t nvs_erase_all(nvs_handle_t handle)
{
    if (handle < 1U || handle > 8U || !s_nvs_handles[handle - 1U].open) {
        return ESP_ERR_INVALID_ARG;
    }
    const char *ns = s_nvs_handles[handle - 1U].ns;
    for (size_t i = 0; i < SHIM_NVS_MAX_ENTRIES; i++) {
        if (s_nvs_entries[i].used && strcmp(s_nvs_entries[i].ns, ns) == 0) {
            s_nvs_entries[i].used = false;
        }
    }
    return ESP_OK;
}

esp_err_t uart_param_config(uart_port_t uart_num, const uart_config_t *uart_config)
{
    (void)uart_num;
    (void)uart_config;
    return ESP_OK;
}

esp_err_t uart_set_pin(uart_port_t uart_num, int tx_io_num, int rx_io_num, int rts_io_num, int cts_io_num)
{
    (void)uart_num;
    (void)tx_io_num;
    (void)rx_io_num;
    (void)rts_io_num;
    (void)cts_io_num;
    return ESP_OK;
}

esp_err_t uart_set_mode(uart_port_t uart_num, uart_mode_t mode)
{
    (void)uart_num;
    (void)mode;
    return ESP_OK;
}

esp_err_t uart_driver_install(uart_port_t uart_num, int rx_buffer_size, int tx_buffer_size,
                              int queue_size, void *uart_queue, int intr_alloc_flags)
{
    (void)uart_num;
    (void)rx_buffer_size;
    (void)tx_buffer_size;
    (void)queue_size;
    (void)uart_queue;
    (void)intr_alloc_flags;
    return ESP_OK;
}

esp_err_t uart_flush_input(uart_port_t uart_num)
{
    (void)uart_num;
    return ESP_OK;
}

int uart_write_bytes(uart_port_t uart_num, const void *src, size_t size)
{
    (void)uart_num;
    (void)src;
    s_uart_tx_count++;
    return (int)size;
}

esp_err_t uart_wait_tx_done(uart_port_t uart_num, TickType_t ticks_to_wait)
{
    (void)uart_num;
    (void)ticks_to_wait;
    return ESP_OK;
}

int uart_read_bytes(uart_port_t uart_num, void *buf, uint32_t length, TickType_t ticks_to_wait)
{
    (void)uart_num;
    (void)ticks_to_wait;
    if (!buf || length == 0 || s_uart_rx_pos >= s_uart_rx_len) {
        return 0;
    }
    size_t avail = s_uart_rx_len - s_uart_rx_pos;
    size_t to_copy = (length < avail) ? (size_t)length : avail;
    memcpy(buf, s_uart_rx_buf + s_uart_rx_pos, to_copy);
    s_uart_rx_pos += to_copy;
    return (int)to_copy;
}

void shim_uart_set_rx(const uint8_t *data, size_t len)
{
    s_uart_rx_pos = 0;
    if (!data || len == 0) {
        s_uart_rx_len = 0;
        return;
    }
    s_uart_rx_len = (len <= sizeof(s_uart_rx_buf)) ? len : sizeof(s_uart_rx_buf);
    memcpy(s_uart_rx_buf, data, s_uart_rx_len);
}

uint32_t shim_uart_tx_count(void)
{
    return s_uart_tx_count;
}

void shim_uart_reset(void)
{
    s_uart_rx_len   = 0;
    s_uart_rx_pos   = 0;
    s_uart_tx_count = 0;
}

void shim_reset_all(void)
{
    memset(s_cache_mem, 0xFF, sizeof(s_cache_mem));
    memset(s_syslog_mem, 0xFF, sizeof(s_syslog_mem));
    memset(s_nvs_entries, 0, sizeof(s_nvs_entries));
    memset(s_nvs_handles, 0, sizeof(s_nvs_handles));
    s_nvs_initialized    = false;
    s_illegal_nor_writes = 0;
    s_erase_count        = 0;
    s_nvs_commits        = 0;
    s_time_us            = 1000000LL;
    s_ota_pending_verify = false;
    s_uart_rx_len        = 0;
    s_uart_rx_pos        = 0;
    s_uart_tx_count      = 0;
}

void shim_set_time_ms(uint32_t ms)
{
    s_time_us = (int64_t)ms * 1000LL;
}

void shim_advance_time_ms(uint32_t delta_ms)
{
    s_time_us += (int64_t)delta_ms * 1000LL;
}

uint32_t shim_nor_illegal_write_count(void)
{
    return s_illegal_nor_writes;
}

uint32_t shim_flash_erase_count(void)
{
    return s_erase_count;
}

uint32_t shim_nvs_commit_count(void)
{
    return s_nvs_commits;
}

uint8_t *shim_get_cache_mem(void)
{
    return s_cache_mem;
}

uint8_t *shim_get_syslog_mem(void)
{
    return s_syslog_mem;
}

const esp_partition_t *esp_ota_get_running_partition(void)
{
    return &s_ota_running_part;
}

esp_err_t esp_ota_get_state_partition(const esp_partition_t *partition, esp_ota_img_states_t *ota_state)
{
    if (!partition || !ota_state) {
        return ESP_ERR_INVALID_ARG;
    }
    *ota_state = s_ota_pending_verify ? ESP_OTA_IMG_PENDING_VERIFY : ESP_OTA_IMG_VALID;
    return ESP_OK;
}

void shim_set_ota_pending_verify(bool pending)
{
    s_ota_pending_verify = pending;
}

/* ---- FIPS 180-4 SHA-256 & RFC 2104 HMAC-SHA256 for host cmd_auth.c testing ---- */
static const uint32_t s_sha256_k[64] = {
    0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
    0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
    0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU, 0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
    0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U, 0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
    0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
    0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U, 0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
    0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
    0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U, 0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U
};

static inline uint32_t sha_rotr(uint32_t x, uint32_t n)
{
    return (x >> n) | (x << (32U - n));
}

typedef struct {
    uint32_t h[8];
    uint8_t  buf[64];
    size_t   buf_len;
    uint64_t total_bits;
} shim_sha256_ctx_t;

static void sha256_compress(shim_sha256_ctx_t *ctx, const uint8_t block[64])
{
    uint32_t w[64];
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)block[i * 4] << 24) |
               ((uint32_t)block[i * 4 + 1] << 16) |
               ((uint32_t)block[i * 4 + 2] << 8) |
               ((uint32_t)block[i * 4 + 3]);
    }
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = sha_rotr(w[i - 15], 7) ^ sha_rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = sha_rotr(w[i - 2], 17) ^ sha_rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    uint32_t a = ctx->h[0], b = ctx->h[1], c = ctx->h[2], d = ctx->h[3];
    uint32_t e = ctx->h[4], f = ctx->h[5], g = ctx->h[6], h = ctx->h[7];

    for (int i = 0; i < 64; i++) {
        uint32_t S1    = sha_rotr(e, 6) ^ sha_rotr(e, 11) ^ sha_rotr(e, 25);
        uint32_t ch    = (e & f) ^ ((~e) & g);
        uint32_t temp1 = h + S1 + ch + s_sha256_k[i] + w[i];
        uint32_t S0    = sha_rotr(a, 2) ^ sha_rotr(a, 13) ^ sha_rotr(a, 22);
        uint32_t maj   = (a & b) ^ (a & c) ^ (b & c);
        uint32_t temp2 = S0 + maj;

        h = g; g = f; f = e; e = d + temp1;
        d = c; c = b; b = a; a = temp1 + temp2;
    }

    ctx->h[0] += a; ctx->h[1] += b; ctx->h[2] += c; ctx->h[3] += d;
    ctx->h[4] += e; ctx->h[5] += f; ctx->h[6] += g; ctx->h[7] += h;
}

static void sha256_init(shim_sha256_ctx_t *ctx)
{
    ctx->h[0] = 0x6a09e667U; ctx->h[1] = 0xbb67ae85U; ctx->h[2] = 0x3c6ef372U; ctx->h[3] = 0xa54ff53aU;
    ctx->h[4] = 0x510e527fU; ctx->h[5] = 0x9b05688cU; ctx->h[6] = 0x1f83d9abU; ctx->h[7] = 0x5be0cd19U;
    ctx->buf_len    = 0;
    ctx->total_bits = 0;
}

static void sha256_update(shim_sha256_ctx_t *ctx, const uint8_t *data, size_t len)
{
    ctx->total_bits += (uint64_t)len * 8ULL;
    size_t i = 0;
    while (i < len) {
        size_t take = 64U - ctx->buf_len;
        if (take > len - i) {
            take = len - i;
        }
        memcpy(ctx->buf + ctx->buf_len, data + i, take);
        ctx->buf_len += take;
        i += take;
        if (ctx->buf_len == 64U) {
            sha256_compress(ctx, ctx->buf);
            ctx->buf_len = 0;
        }
    }
}

static void sha256_final(shim_sha256_ctx_t *ctx, uint8_t out[32])
{
    ctx->buf[ctx->buf_len++] = 0x80U;
    if (ctx->buf_len > 56U) {
        memset(ctx->buf + ctx->buf_len, 0, 64U - ctx->buf_len);
        sha256_compress(ctx, ctx->buf);
        ctx->buf_len = 0;
    }
    memset(ctx->buf + ctx->buf_len, 0, 56U - ctx->buf_len);
    for (int i = 0; i < 8; i++) {
        ctx->buf[56 + i] = (uint8_t)(ctx->total_bits >> (56 - i * 8));
    }
    sha256_compress(ctx, ctx->buf);
    for (int i = 0; i < 8; i++) {
        out[i * 4]     = (uint8_t)(ctx->h[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(ctx->h[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(ctx->h[i] >> 8);
        out[i * 4 + 3] = (uint8_t)(ctx->h[i]);
    }
}

static const mbedtls_md_info_t s_md_sha256_info = { .type = MBEDTLS_MD_SHA256 };

const mbedtls_md_info_t *mbedtls_md_info_from_type(mbedtls_md_type_t md_type)
{
    if (md_type == MBEDTLS_MD_SHA256) {
        return &s_md_sha256_info;
    }
    return NULL;
}

int mbedtls_md_hmac(const mbedtls_md_info_t *md_info,
                    const unsigned char *key,
                    size_t keylen,
                    const unsigned char *input,
                    size_t ilen,
                    unsigned char *output)
{
    if (!md_info || md_info->type != MBEDTLS_MD_SHA256 || !key || !output) {
        return -1;
    }
    uint8_t k_block[64];
    memset(k_block, 0, sizeof(k_block));
    if (keylen > 64U) {
        shim_sha256_ctx_t kctx;
        sha256_init(&kctx);
        sha256_update(&kctx, key, keylen);
        sha256_final(&kctx, k_block);
    } else if (keylen > 0U) {
        memcpy(k_block, key, keylen);
    }

    uint8_t ipad[64], opad[64];
    for (size_t i = 0; i < 64U; i++) {
        ipad[i] = (uint8_t)(k_block[i] ^ 0x36U);
        opad[i] = (uint8_t)(k_block[i] ^ 0x5CU);
    }

    uint8_t inner_hash[32];
    shim_sha256_ctx_t ictx;
    sha256_init(&ictx);
    sha256_update(&ictx, ipad, sizeof(ipad));
    if (input && ilen > 0U) {
        sha256_update(&ictx, input, ilen);
    }
    sha256_final(&ictx, inner_hash);

    shim_sha256_ctx_t octx;
    sha256_init(&octx);
    sha256_update(&octx, opad, sizeof(opad));
    sha256_update(&octx, inner_hash, sizeof(inner_hash));
    sha256_final(&octx, output);
    return 0;
}
