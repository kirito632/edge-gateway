#include "ui_internal.h"

#if CONFIG_GATEWAY_TOUCH_ENABLE

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_log.h"

#define TOUCH_SPI_HOST        SPI3_HOST
#define TOUCH_SPI_CLOCK_HZ    (2 * 1000 * 1000)
#define TOUCH_CMD_Z1          0xB1U
#define TOUCH_CMD_X           0xD1U
#define TOUCH_CMD_Y           0x91U
#define TOUCH_CMD_POWER_DOWN  0x80U

#define TOUCH_Z_THRESHOLD     80U
#define TOUCH_RAW_MIN         220
#define TOUCH_RAW_MAX         3880
#define TOUCH_SAMPLES         5

static const char *TAG = "ui_touch";
static spi_device_handle_t s_touch_spi = NULL;
static bool s_was_pressed = false;
static int32_t s_last_x = 0;
static int32_t s_last_y = 0;

static uint16_t xpt2046_read_cmd(uint8_t cmd)
{
    uint8_t tx[3] = { cmd, 0x00, 0x00 };
    uint8_t rx[3] = { 0, 0, 0 };
    spi_transaction_t t = {
        .length    = 24,
        .tx_buffer = tx,
        .rx_buffer = rx,
    };
    if (spi_device_polling_transmit(s_touch_spi, &t) != ESP_OK) {
        return 0;
    }
    return (uint16_t)((((uint16_t)rx[1] << 8) | rx[2]) >> 3) & 0x0FFFU;
}

static uint16_t median5(uint16_t v[TOUCH_SAMPLES])
{
    for (int i = 1; i < TOUCH_SAMPLES; i++) {
        uint16_t key = v[i];
        int j = i - 1;
        while (j >= 0 && v[j] > key) {
            v[j + 1] = v[j];
            j--;
        }
        v[j + 1] = key;
    }
    return v[TOUCH_SAMPLES / 2];
}

static int32_t map_axis(uint16_t raw, int32_t out_max, bool mirror)
{
    int32_t clamped = (int32_t)raw;
    if (clamped < TOUCH_RAW_MIN) clamped = TOUCH_RAW_MIN;
    if (clamped > TOUCH_RAW_MAX) clamped = TOUCH_RAW_MAX;
    int32_t scaled = (clamped - TOUCH_RAW_MIN) * (out_max - 1) / (TOUCH_RAW_MAX - TOUCH_RAW_MIN);
    return mirror ? ((out_max - 1) - scaled) : scaled;
}

static void xpt2046_read_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    if (!s_touch_spi) {
        data->state = LV_INDEV_STATE_RELEASED;
        return;
    }

#if CONFIG_GATEWAY_TOUCH_IRQ_PIN >= 0
    if (gpio_get_level(CONFIG_GATEWAY_TOUCH_IRQ_PIN) != 0) {
        s_was_pressed = false;
        data->point.x = s_last_x;
        data->point.y = s_last_y;
        data->state = LV_INDEV_STATE_RELEASED;
        return;
    }
#endif

    uint16_t z1 = xpt2046_read_cmd(TOUCH_CMD_Z1);
    if (z1 < TOUCH_Z_THRESHOLD) {
        (void)xpt2046_read_cmd(TOUCH_CMD_POWER_DOWN);
        s_was_pressed = false;
        data->point.x = s_last_x;
        data->point.y = s_last_y;
        data->state = LV_INDEV_STATE_RELEASED;
        return;
    }

    uint16_t xs[TOUCH_SAMPLES];
    uint16_t ys[TOUCH_SAMPLES];
    for (int i = 0; i < TOUCH_SAMPLES; i++) {
        xs[i] = xpt2046_read_cmd(TOUCH_CMD_X);
        ys[i] = xpt2046_read_cmd(TOUCH_CMD_Y);
    }
    (void)xpt2046_read_cmd(TOUCH_CMD_POWER_DOWN);

    uint16_t raw_x = median5(xs);
    uint16_t raw_y = median5(ys);

#if CONFIG_GATEWAY_TOUCH_SWAP_XY
    uint16_t tmp = raw_x;
    raw_x = raw_y;
    raw_y = tmp;
#endif

    bool mirror_x = false;
    bool mirror_y = false;
#if CONFIG_GATEWAY_TOUCH_MIRROR_X
    mirror_x = true;
#endif
#if CONFIG_GATEWAY_TOUCH_MIRROR_Y
    mirror_y = true;
#endif

    int32_t px = map_axis(raw_x, LCD_H_RES, mirror_x);
    int32_t py = map_axis(raw_y, LCD_V_RES, mirror_y);

    if (!s_was_pressed) {
        s_was_pressed = true;
        ESP_LOGI(TAG, "Touch press: raw(%u,%u) z=%u -> (%ld,%ld)",
                 (unsigned)raw_x, (unsigned)raw_y, (unsigned)z1,
                 (long)px, (long)py);
        ui_post_btn_event(BTN_BIT_TOUCH_WAKE);
    }

    s_last_x = px;
    s_last_y = py;
    data->point.x = px;
    data->point.y = py;
    data->state = LV_INDEV_STATE_PRESSED;
}

esp_err_t ui_touch_xpt2046_init(lv_display_t *disp)
{
    if (!disp) {
        return ESP_ERR_INVALID_ARG;
    }

#if CONFIG_GATEWAY_TOUCH_IRQ_PIN >= 0
    gpio_config_t irq_cfg = {
        .pin_bit_mask = (1ULL << CONFIG_GATEWAY_TOUCH_IRQ_PIN),
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&irq_cfg));
#endif

    spi_bus_config_t buscfg = {
        .sclk_io_num     = CONFIG_GATEWAY_TOUCH_CLK_PIN,
        .mosi_io_num     = CONFIG_GATEWAY_TOUCH_MOSI_PIN,
        .miso_io_num     = CONFIG_GATEWAY_TOUCH_MISO_PIN,
        .quadwp_io_num   = -1,
        .quadhd_io_num   = -1,
        .max_transfer_sz = 32,
    };
    esp_err_t err = spi_bus_initialize(TOUCH_SPI_HOST, &buscfg, SPI_DMA_DISABLED);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SPI3 init failed: %s", esp_err_to_name(err));
        return err;
    }

    spi_device_interface_config_t devcfg = {
        .clock_speed_hz = TOUCH_SPI_CLOCK_HZ,
        .mode           = 0,
        .spics_io_num   = CONFIG_GATEWAY_TOUCH_CS_PIN,
        .queue_size     = 1,
    };
    err = spi_bus_add_device(TOUCH_SPI_HOST, &devcfg, &s_touch_spi);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SPI3 add device failed: %s", esp_err_to_name(err));
        return err;
    }

    /* Arm PENIRQ */
    (void)xpt2046_read_cmd(TOUCH_CMD_POWER_DOWN);

    if (lvgl_port_lock(0)) {
        lv_indev_t *indev = lv_indev_create();
        lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
        lv_indev_set_read_cb(indev, xpt2046_read_cb);
        lv_indev_set_display(indev, disp);
        lvgl_port_unlock();
    }

    ESP_LOGI(TAG, "XPT2046 touch ready on SPI3 (CLK=%d CS=%d MOSI=%d MISO=%d IRQ=%d)",
             CONFIG_GATEWAY_TOUCH_CLK_PIN,
             CONFIG_GATEWAY_TOUCH_CS_PIN,
             CONFIG_GATEWAY_TOUCH_MOSI_PIN,
             CONFIG_GATEWAY_TOUCH_MISO_PIN,
             CONFIG_GATEWAY_TOUCH_IRQ_PIN);
    return ESP_OK;
}

#else

esp_err_t ui_touch_xpt2046_init(lv_display_t *disp)
{
    (void)disp;
    return ESP_OK;
}

#endif
