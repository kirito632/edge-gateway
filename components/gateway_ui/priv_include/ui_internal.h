#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "esp_lvgl_port.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "gateway_ui.h"
#include "sdkconfig.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LCD_HOST               SPI2_HOST
#define LCD_H_RES              240
#define LCD_V_RES              320
#define LCD_PIXEL_CLOCK_HZ     (CONFIG_GATEWAY_LCD_PIXEL_CLOCK_MHZ * 1000 * 1000)
#define LCD_DRAW_BUF_LINES     40
#define SYSLOG_PAGE_ROWS       6
#define BTN_DEBOUNCE_US        40000LL

#define BTN_BIT_NET            (1U << 0)
#define BTN_BIT_PAGE           (1U << 1)
#define BTN_BIT_UP             (1U << 2)
#define BTN_BIT_DOWN           (1U << 3)

typedef enum {
    UI_PAGE_MAIN = 0,
    UI_PAGE_SYSLOG = 1,
} ui_page_t;

/* Palette */
#define COL_BG         lv_color_hex(0x0B1220)
#define COL_TOPBAR     lv_color_hex(0x111C33)
#define COL_CARD       lv_color_hex(0x162238)
#define COL_BORDER     lv_color_hex(0x263859)
#define COL_TEXT_MAIN  lv_color_hex(0xF8FAFC)
#define COL_TEXT_MUTED lv_color_hex(0x94A3B8)
#define COL_CYAN       lv_color_hex(0x38BDF8)
#define COL_ORANGE     lv_color_hex(0xFB923C)
#define COL_TEAL       lv_color_hex(0x22D3EE)
#define COL_YELLOW     lv_color_hex(0xFACC15)
#define COL_GREEN      lv_color_hex(0x22C55E)
#define COL_AMBER      lv_color_hex(0xF59E0B)
#define COL_RED        lv_color_hex(0xEF4444)

/* BSP layer (ui_bsp.c) */
esp_err_t ui_bsp_display_init(lv_display_t **out_disp);
void ui_bsp_set_backlight(bool on);
esp_err_t ui_bsp_panel_disp_on_off(bool on);
void ui_bsp_buttons_init(TaskHandle_t notify_task);
bool ui_bsp_debounce_accept(int64_t now_us, int64_t *last_trigger_us);

/* Screen modules (ui_screen_main.c / ui_screen_syslog.c) */
lv_obj_t *ui_screen_main_build(void);
void ui_screen_main_refresh_locked(void);

lv_obj_t *ui_screen_syslog_build(void);
void ui_screen_syslog_refresh_locked(uint32_t *syslog_offset);

/* Shared coordinator helpers (gateway_ui.c) */
void ui_get_state_snapshot(gateway_ui_state_t *out);
int ui_get_sleep_remain_sec(void);

#ifdef __cplusplus
}
#endif
