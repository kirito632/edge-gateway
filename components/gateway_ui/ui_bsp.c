#include "ui_internal.h"

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_lcd_ili9341.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_log.h"

static const char *TAG = "ui_bsp";

static esp_lcd_panel_io_handle_t s_io_handle    = NULL;
static esp_lcd_panel_handle_t    s_panel_handle = NULL;
static lv_display_t             *s_lvgl_disp    = NULL;
static TaskHandle_t              s_notify_task  = NULL;

void ui_bsp_set_backlight(bool on)
{
#if CONFIG_GATEWAY_LCD_BL_PIN >= 0
    gpio_set_level(CONFIG_GATEWAY_LCD_BL_PIN, on ? 1 : 0);
#else
    (void)on;
#endif
}

esp_err_t ui_bsp_panel_disp_on_off(bool on)
{
    if (!s_panel_handle) {
        return ESP_ERR_INVALID_STATE;
    }
    return esp_lcd_panel_disp_on_off(s_panel_handle, on);
}

esp_err_t ui_bsp_display_init(lv_display_t **out_disp)
{
    /* 1. Backlight GPIO */
#if CONFIG_GATEWAY_LCD_BL_PIN >= 0
    gpio_config_t bl_cfg = {
        .pin_bit_mask = (1ULL << CONFIG_GATEWAY_LCD_BL_PIN),
        .mode         = GPIO_MODE_OUTPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&bl_cfg));
    ui_bsp_set_backlight(true);
#endif

    /* 2. SPI Bus for ILI9341 */
    spi_bus_config_t buscfg = ILI9341_PANEL_BUS_SPI_CONFIG(
        CONFIG_GATEWAY_LCD_SCLK_PIN,
        CONFIG_GATEWAY_LCD_MOSI_PIN,
        LCD_H_RES * LCD_DRAW_BUF_LINES * sizeof(uint16_t)
    );
    ESP_ERROR_CHECK(spi_bus_initialize(LCD_HOST, &buscfg, SPI_DMA_CH_AUTO));

    /* 3. LCD Panel IO */
    esp_lcd_panel_io_spi_config_t io_cfg = {
        .dc_gpio_num       = CONFIG_GATEWAY_LCD_DC_PIN,
        .cs_gpio_num       = CONFIG_GATEWAY_LCD_CS_PIN,
        .pclk_hz           = LCD_PIXEL_CLOCK_HZ,
        .lcd_cmd_bits      = 8,
        .lcd_param_bits    = 8,
        .spi_mode          = 0,
        .trans_queue_depth = 10,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)LCD_HOST, &io_cfg, &s_io_handle));

    /* 4. ILI9341 Panel Driver */
    esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = CONFIG_GATEWAY_LCD_RST_PIN,
        .rgb_endian     = LCD_RGB_ENDIAN_BGR,
        .bits_per_pixel = 16,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_ili9341(s_io_handle, &panel_cfg, &s_panel_handle));
    ESP_ERROR_CHECK(esp_lcd_panel_reset(s_panel_handle));
    ESP_ERROR_CHECK(esp_lcd_panel_init(s_panel_handle));
    ESP_ERROR_CHECK(esp_lcd_panel_mirror(s_panel_handle, true, false));
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(s_panel_handle, true));

    /* 5. Initialize esp_lvgl_port (safe DMA fallback for double buffering) */
    bool use_double_buf = false;
#ifdef CONFIG_GATEWAY_LCD_DOUBLE_BUFFER
    {
        const size_t single_buf_bytes = LCD_H_RES * LCD_DRAW_BUF_LINES * sizeof(uint16_t);
        const size_t min_dma_bytes    = (2U * single_buf_bytes) + 16384U;
        size_t largest_dma = heap_caps_get_largest_free_block(MALLOC_CAP_DMA);
        if (largest_dma >= min_dma_bytes) {
            use_double_buf = true;
        } else {
            ESP_LOGW(TAG, "DMA RAM too low for double buffer (largest=%u, need=%u) -> fallback single",
                     (unsigned)largest_dma, (unsigned)min_dma_bytes);
        }
    }
#endif

    lvgl_port_cfg_t lvgl_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    lvgl_cfg.task_priority = 3;
    lvgl_cfg.task_stack    = 8192;
    lvgl_cfg.task_affinity = 1;
    ESP_ERROR_CHECK(lvgl_port_init(&lvgl_cfg));

    const lvgl_port_display_cfg_t disp_cfg = {
        .io_handle     = s_io_handle,
        .panel_handle  = s_panel_handle,
        .buffer_size   = LCD_H_RES * LCD_DRAW_BUF_LINES,
        .double_buffer = use_double_buf,
        .hres          = LCD_H_RES,
        .vres          = LCD_V_RES,
        .monochrome    = false,
        .color_format  = LV_COLOR_FORMAT_RGB565,
        .rotation = {
            .swap_xy  = false,
            .mirror_x = true,
            .mirror_y = false,
        },
        .flags = {
            .buff_dma   = true,
            .swap_bytes = true,
        },
    };
    s_lvgl_disp = lvgl_port_add_disp(&disp_cfg);
    if (!s_lvgl_disp) {
        ESP_LOGE(TAG, "Failed to add LVGL display");
        return ESP_FAIL;
    }

    if (out_disp) {
        *out_disp = s_lvgl_disp;
    }

    ESP_LOGI(TAG, "ILI9341 LVGL display ready (240x320, pclk=%dMHz, dbl_buf=%d)",
             CONFIG_GATEWAY_LCD_PIXEL_CLOCK_MHZ,
             use_double_buf ? 1 : 0);
    return ESP_OK;
}

static void IRAM_ATTR btn_isr_handler(void *arg)
{
    uint32_t bit = (uint32_t)(uintptr_t)arg;
    TaskHandle_t task = s_notify_task;
    if (task != NULL) {
        BaseType_t hpw = pdFALSE;
        xTaskNotifyFromISR(task, bit, eSetBits, &hpw);
        if (hpw == pdTRUE) {
            portYIELD_FROM_ISR();
        }
    }
}

void ui_bsp_buttons_init(TaskHandle_t notify_task)
{
    s_notify_task = notify_task;

    uint64_t negedge_mask = 0;
#if CONFIG_GATEWAY_BTN_UP_PIN >= 0
    negedge_mask |= (1ULL << CONFIG_GATEWAY_BTN_UP_PIN);
#endif
#if CONFIG_GATEWAY_BTN_DOWN_PIN >= 0
    negedge_mask |= (1ULL << CONFIG_GATEWAY_BTN_DOWN_PIN);
#endif
#if CONFIG_GATEWAY_SIM_OFFLINE_SW_PIN >= 0
    negedge_mask |= (1ULL << CONFIG_GATEWAY_SIM_OFFLINE_SW_PIN);
#endif

    if (negedge_mask != 0) {
        gpio_config_t io_cfg = {
            .pin_bit_mask = negedge_mask,
            .mode         = GPIO_MODE_INPUT,
            .pull_up_en   = GPIO_PULLUP_ENABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type    = GPIO_INTR_NEGEDGE,
        };
        ESP_ERROR_CHECK(gpio_config(&io_cfg));
    }

    /* PAGE button uses ANYEDGE so ui_ctrl_task detects release short-press vs 3s hold */
#if CONFIG_GATEWAY_BTN_PAGE_PIN >= 0
    {
        gpio_config_t page_cfg = {
            .pin_bit_mask = (1ULL << CONFIG_GATEWAY_BTN_PAGE_PIN),
            .mode         = GPIO_MODE_INPUT,
            .pull_up_en   = GPIO_PULLUP_ENABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type    = GPIO_INTR_ANYEDGE,
        };
        ESP_ERROR_CHECK(gpio_config(&page_cfg));
    }
#endif

    if (negedge_mask != 0 || CONFIG_GATEWAY_BTN_PAGE_PIN >= 0) {
        esp_err_t isr_err = gpio_install_isr_service(0);
        if (isr_err != ESP_OK && isr_err != ESP_ERR_INVALID_STATE) {
            ESP_ERROR_CHECK(isr_err);
        }

#if CONFIG_GATEWAY_SIM_OFFLINE_SW_PIN >= 0
        ESP_ERROR_CHECK(gpio_isr_handler_add(CONFIG_GATEWAY_SIM_OFFLINE_SW_PIN,
                                             btn_isr_handler,
                                             (void *)(uintptr_t)BTN_BIT_NET));
#endif
#if CONFIG_GATEWAY_BTN_PAGE_PIN >= 0
        ESP_ERROR_CHECK(gpio_isr_handler_add(CONFIG_GATEWAY_BTN_PAGE_PIN,
                                             btn_isr_handler,
                                             (void *)(uintptr_t)BTN_BIT_PAGE_EDGE));
#endif
#if CONFIG_GATEWAY_BTN_UP_PIN >= 0
        ESP_ERROR_CHECK(gpio_isr_handler_add(CONFIG_GATEWAY_BTN_UP_PIN,
                                             btn_isr_handler,
                                             (void *)(uintptr_t)BTN_BIT_UP));
#endif
#if CONFIG_GATEWAY_BTN_DOWN_PIN >= 0
        ESP_ERROR_CHECK(gpio_isr_handler_add(CONFIG_GATEWAY_BTN_DOWN_PIN,
                                             btn_isr_handler,
                                             (void *)(uintptr_t)BTN_BIT_DOWN));
#endif
    }
}

int ui_bsp_read_page_btn_level(void)
{
#if CONFIG_GATEWAY_BTN_PAGE_PIN >= 0
    return gpio_get_level(CONFIG_GATEWAY_BTN_PAGE_PIN);
#else
    return 1;
#endif
}

bool ui_bsp_debounce_accept(int64_t now_us, int64_t *last_trigger_us)
{
    if (*last_trigger_us != 0 && (now_us - *last_trigger_us) < BTN_DEBOUNCE_US) {
        return false;
    }
    *last_trigger_us = now_us;
    return true;
}
