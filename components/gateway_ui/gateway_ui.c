#include "gateway_ui.h"
#include "edge_storage.h"
#include "net_mqtt.h"

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_lcd_ili9341.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#include <stdio.h>
#include <string.h>

static const char *TAG = "gateway_ui";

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

typedef enum {
    NET_BADGE_INIT = 0,
    NET_BADGE_SIM_OFF,
    NET_BADGE_MQTT_ON,
    NET_BADGE_MQTT_WAIT,
    NET_BADGE_WIFI_WAIT,
} net_badge_state_t;

typedef struct {
    bool              initialized;
    net_badge_state_t badge;
    char              temp_str[24];
    int32_t           temp_bar;
    char              humi_str[24];
    int32_t           humi_bar;
    char              light_str[24];
    int32_t           light_bar;
    char              cache_str[48];
    bool              cache_warn;
    char              ip_sleep_str[48];
} main_render_cache_t;

typedef struct {
    bool   initialized;
    char   range_str[32];
    char   tag_str[SYSLOG_PAGE_ROWS][32];
    int    tag_lvl[SYSLOG_PAGE_ROWS];
    char   msg_str[SYSLOG_PAGE_ROWS][56];
    char   footer_str[48];
} syslog_render_cache_t;

/* Hardware handles */
static esp_lcd_panel_io_handle_t s_io_handle    = NULL;
static esp_lcd_panel_handle_t    s_panel_handle = NULL;
static lv_display_t             *s_lvgl_disp    = NULL;
static TaskHandle_t              s_ui_ctrl_task = NULL;

/* State synchronization */
static SemaphoreHandle_t  s_state_mutex = NULL;
static gateway_ui_state_t s_state       = {0};

/* Dirty-check render caches (accessed only under lvgl_port_lock) */
static main_render_cache_t   s_main_cache   = {0};
static syslog_render_cache_t s_syslog_cache = {0};

/* UI page & sleep state */
static ui_page_t s_active_page      = UI_PAGE_MAIN;
static uint32_t  s_syslog_offset    = 0;
static bool      s_screen_sleeping  = false;
static int64_t   s_last_activity_us = 0;

/* LVGL screens */
static lv_obj_t *s_scr_main   = NULL;
static lv_obj_t *s_scr_syslog = NULL;
static lv_obj_t *s_scr_sleep  = NULL;

/* Main screen widgets */
static lv_obj_t *s_lbl_net_badge = NULL;
static lv_obj_t *s_lbl_temp_val  = NULL;
static lv_obj_t *s_bar_temp      = NULL;
static lv_obj_t *s_lbl_humi_val  = NULL;
static lv_obj_t *s_bar_humi      = NULL;
static lv_obj_t *s_lbl_light_val = NULL;
static lv_obj_t *s_bar_light     = NULL;
static lv_obj_t *s_lbl_cache     = NULL;
static lv_obj_t *s_lbl_ip_sleep  = NULL;

/* Syslog screen widgets */
static lv_obj_t *s_lbl_log_range  = NULL;
static lv_obj_t *s_lbl_log_footer = NULL;
static lv_obj_t *s_lbl_log_rows[SYSLOG_PAGE_ROWS];
static lv_obj_t *s_lbl_log_tags[SYSLOG_PAGE_ROWS];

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

static void set_backlight(bool on)
{
#if CONFIG_GATEWAY_LCD_BL_PIN >= 0
    gpio_set_level(CONFIG_GATEWAY_LCD_BL_PIN, on ? 1 : 0);
#endif
}

static lv_obj_t *create_metric_card(lv_obj_t *parent, int y_pos,
                                    const char *title, lv_color_t accent,
                                    lv_obj_t **out_val_lbl, lv_obj_t **out_bar,
                                    int32_t bar_min, int32_t bar_max)
{
    lv_obj_t *card = lv_obj_create(parent);
    lv_obj_set_size(card, 224, 60);
    lv_obj_set_pos(card, 8, y_pos);
    lv_obj_set_style_bg_color(card, COL_CARD, 0);
    lv_obj_set_style_border_color(card, COL_BORDER, 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_radius(card, 8, 0);
    lv_obj_set_style_pad_all(card, 0, 0);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    /* Left accent stripe */
    lv_obj_t *stripe = lv_obj_create(card);
    lv_obj_set_size(stripe, 4, 44);
    lv_obj_set_pos(stripe, 6, 7);
    lv_obj_set_style_bg_color(stripe, accent, 0);
    lv_obj_set_style_border_width(stripe, 0, 0);
    lv_obj_set_style_radius(stripe, 2, 0);

    lv_obj_t *lbl_title = lv_label_create(card);
    lv_label_set_text(lbl_title, title);
    lv_obj_set_pos(lbl_title, 18, 6);
    lv_obj_set_style_text_font(lbl_title, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(lbl_title, COL_TEXT_MUTED, 0);

    lv_obj_t *lbl_val = lv_label_create(card);
    lv_label_set_text(lbl_val, "--");
    lv_obj_set_pos(lbl_val, 18, 22);
    lv_obj_set_style_text_font(lbl_val, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(lbl_val, COL_TEXT_MAIN, 0);
    *out_val_lbl = lbl_val;

    lv_obj_t *bar = lv_bar_create(card);
    lv_obj_set_size(bar, 72, 8);
    lv_obj_set_pos(bar, 140, 32);
    lv_bar_set_range(bar, bar_min, bar_max);
    lv_bar_set_value(bar, bar_min, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(bar, lv_color_hex(0x0F172A), LV_PART_MAIN);
    lv_obj_set_style_bg_color(bar, accent, LV_PART_INDICATOR);
    lv_obj_set_style_radius(bar, 4, LV_PART_MAIN);
    lv_obj_set_style_radius(bar, 4, LV_PART_INDICATOR);
    *out_bar = bar;

    return card;
}

static void build_main_screen(void)
{
    s_scr_main = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s_scr_main, COL_BG, 0);
    lv_obj_clear_flag(s_scr_main, LV_OBJ_FLAG_SCROLLABLE);

    /* Top Bar */
    lv_obj_t *topbar = lv_obj_create(s_scr_main);
    lv_obj_set_size(topbar, LCD_H_RES, 34);
    lv_obj_set_pos(topbar, 0, 0);
    lv_obj_set_style_bg_color(topbar, COL_TOPBAR, 0);
    lv_obj_set_style_border_width(topbar, 0, 0);
    lv_obj_set_style_radius(topbar, 0, 0);
    lv_obj_set_style_pad_all(topbar, 0, 0);
    lv_obj_clear_flag(topbar, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *lbl_brand = lv_label_create(topbar);
    lv_label_set_text(lbl_brand, "ESP32-S3 GATEWAY");
    lv_obj_set_pos(lbl_brand, 8, 9);
    lv_obj_set_style_text_font(lbl_brand, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(lbl_brand, COL_CYAN, 0);

    s_lbl_net_badge = lv_label_create(topbar);
    lv_label_set_text(s_lbl_net_badge, "INIT");
    lv_obj_align(s_lbl_net_badge, LV_ALIGN_RIGHT_MID, -8, 0);
    lv_obj_set_style_text_font(s_lbl_net_badge, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(s_lbl_net_badge, COL_TEXT_MAIN, 0);
    lv_obj_set_style_bg_color(s_lbl_net_badge, COL_AMBER, 0);
    lv_obj_set_style_bg_opa(s_lbl_net_badge, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_hor(s_lbl_net_badge, 6, 0);
    lv_obj_set_style_pad_ver(s_lbl_net_badge, 2, 0);
    lv_obj_set_style_radius(s_lbl_net_badge, 4, 0);

    /* Three Telemetry Cards */
    create_metric_card(s_scr_main, 42,  "TEMPERATURE", COL_ORANGE, &s_lbl_temp_val,  &s_bar_temp,  0, 50);
    create_metric_card(s_scr_main, 108, "HUMIDITY",    COL_TEAL,   &s_lbl_humi_val,  &s_bar_humi,  0, 100);
    create_metric_card(s_scr_main, 174, "LIGHT LUX",   COL_YELLOW, &s_lbl_light_val, &s_bar_light, 0, 1000);

    /* Cache & Network Info Card */
    lv_obj_t *info_card = lv_obj_create(s_scr_main);
    lv_obj_set_size(info_card, 224, 52);
    lv_obj_set_pos(info_card, 8, 240);
    lv_obj_set_style_bg_color(info_card, COL_CARD, 0);
    lv_obj_set_style_border_color(info_card, COL_BORDER, 0);
    lv_obj_set_style_border_width(info_card, 1, 0);
    lv_obj_set_style_radius(info_card, 8, 0);
    lv_obj_set_style_pad_all(info_card, 0, 0);
    lv_obj_clear_flag(info_card, LV_OBJ_FLAG_SCROLLABLE);

    s_lbl_cache = lv_label_create(info_card);
    lv_label_set_text(s_lbl_cache, "Cache: 0   Pub: 0");
    lv_obj_set_pos(s_lbl_cache, 10, 7);
    lv_obj_set_style_text_font(s_lbl_cache, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_lbl_cache, COL_GREEN, 0);

    s_lbl_ip_sleep = lv_label_create(info_card);
    lv_label_set_text(s_lbl_ip_sleep, "IP: 0.0.0.0   Sleep: 10s");
    lv_obj_set_pos(s_lbl_ip_sleep, 10, 29);
    lv_obj_set_style_text_font(s_lbl_ip_sleep, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(s_lbl_ip_sleep, COL_TEXT_MUTED, 0);

    /* Bottom Footer Hint */
    lv_obj_t *footer = lv_label_create(s_scr_main);
    lv_label_set_text(footer, "[P] Syslog    [N] Net Off/On");
    lv_obj_align(footer, LV_ALIGN_BOTTOM_MID, 0, -5);
    lv_obj_set_style_text_font(footer, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(footer, lv_color_hex(0x64748B), 0);
}

static void build_syslog_screen(void)
{
    s_scr_syslog = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s_scr_syslog, COL_BG, 0);
    lv_obj_clear_flag(s_scr_syslog, LV_OBJ_FLAG_SCROLLABLE);

    /* Top Bar */
    lv_obj_t *topbar = lv_obj_create(s_scr_syslog);
    lv_obj_set_size(topbar, LCD_H_RES, 34);
    lv_obj_set_pos(topbar, 0, 0);
    lv_obj_set_style_bg_color(topbar, COL_TOPBAR, 0);
    lv_obj_set_style_border_width(topbar, 0, 0);
    lv_obj_set_style_radius(topbar, 0, 0);
    lv_obj_set_style_pad_all(topbar, 0, 0);
    lv_obj_clear_flag(topbar, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *lbl_title = lv_label_create(topbar);
    lv_label_set_text(lbl_title, "SYSLOG (REV)");
    lv_obj_set_pos(lbl_title, 8, 9);
    lv_obj_set_style_text_font(lbl_title, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(lbl_title, COL_CYAN, 0);

    s_lbl_log_range = lv_label_create(topbar);
    lv_label_set_text(s_lbl_log_range, "0 / 0");
    lv_obj_align(s_lbl_log_range, LV_ALIGN_RIGHT_MID, -8, 0);
    lv_obj_set_style_text_font(s_lbl_log_range, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(s_lbl_log_range, COL_TEXT_MUTED, 0);

    /* 6 Log Row Cards */
    for (int i = 0; i < SYSLOG_PAGE_ROWS; i++) {
        lv_obj_t *row = lv_obj_create(s_scr_syslog);
        lv_obj_set_size(row, 226, 40);
        lv_obj_set_pos(row, 7, 40 + i * 42);
        lv_obj_set_style_bg_color(row, COL_CARD, 0);
        lv_obj_set_style_border_color(row, COL_BORDER, 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_radius(row, 6, 0);
        lv_obj_set_style_pad_all(row, 0, 0);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *tag = lv_label_create(row);
        lv_label_set_text(tag, " ");
        lv_obj_set_pos(tag, 6, 4);
        lv_obj_set_style_text_font(tag, &lv_font_montserrat_12, 0);
        lv_obj_set_style_text_color(tag, COL_GREEN, 0);
        s_lbl_log_tags[i] = tag;

        lv_obj_t *msg = lv_label_create(row);
        lv_label_set_text(msg, "");
        lv_obj_set_pos(msg, 6, 20);
        lv_obj_set_width(msg, 214);
        lv_label_set_long_mode(msg, LV_LABEL_LONG_CLIP);
        lv_obj_set_style_text_font(msg, &lv_font_montserrat_12, 0);
        lv_obj_set_style_text_color(msg, COL_TEXT_MAIN, 0);
        s_lbl_log_rows[i] = msg;
    }

    s_lbl_log_footer = lv_label_create(s_scr_syslog);
    lv_label_set_text(s_lbl_log_footer, "[P] Main [U/D] Scroll  Sleep:10s");
    lv_obj_align(s_lbl_log_footer, LV_ALIGN_BOTTOM_MID, 0, -5);
    lv_obj_set_style_text_font(s_lbl_log_footer, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(s_lbl_log_footer, lv_color_hex(0x64748B), 0);
}

static void build_sleep_screen(void)
{
    s_scr_sleep = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s_scr_sleep, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_scr_sleep, LV_OPA_COVER, 0);
    lv_obj_clear_flag(s_scr_sleep, LV_OBJ_FLAG_SCROLLABLE);
}

static int get_sleep_remain_sec(void)
{
    int64_t elapsed_sec = (esp_timer_get_time() - s_last_activity_us) / 1000000LL;
    int remain = CONFIG_GATEWAY_SCREEN_SLEEP_SEC - (int)elapsed_sec;
    return (remain > 0) ? remain : 0;
}

static void refresh_main_screen_locked(void)
{
    gateway_ui_state_t snap;
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    snap = s_state;
    xSemaphoreGive(s_state_mutex);

    char buf[64];
    bool force = !s_main_cache.initialized;

    /* Network Badge (dirty-checked) */
    net_badge_state_t badge;
    const char *badge_text;
    lv_color_t  badge_col;
    if (snap.sim_offline) {
        badge      = NET_BADGE_SIM_OFF;
        badge_text = "SIM OFF";
        badge_col  = COL_RED;
    } else if (snap.mqtt_connected) {
        badge      = NET_BADGE_MQTT_ON;
        badge_text = "MQTT ON";
        badge_col  = COL_GREEN;
    } else if (snap.wifi_connected) {
        badge      = NET_BADGE_MQTT_WAIT;
        badge_text = "MQTT...";
        badge_col  = COL_AMBER;
    } else {
        badge      = NET_BADGE_WIFI_WAIT;
        badge_text = "WIFI...";
        badge_col  = COL_RED;
    }
    if (force || badge != s_main_cache.badge) {
        lv_label_set_text(s_lbl_net_badge, badge_text);
        lv_obj_set_style_bg_color(s_lbl_net_badge, badge_col, 0);
        s_main_cache.badge = badge;
    }

    /* Telemetry Values & Bars (dirty-checked) */
    snprintf(buf, sizeof(buf), "%.1f C", snap.telemetry.temperature);
    if (force || strcmp(buf, s_main_cache.temp_str) != 0) {
        lv_label_set_text(s_lbl_temp_val, buf);
        strncpy(s_main_cache.temp_str, buf, sizeof(s_main_cache.temp_str) - 1);
        s_main_cache.temp_str[sizeof(s_main_cache.temp_str) - 1] = '\0';
    }
    int32_t t_val = (int32_t)snap.telemetry.temperature;
    if (t_val < 0) t_val = 0;
    if (t_val > 50) t_val = 50;
    if (force || t_val != s_main_cache.temp_bar) {
        lv_bar_set_value(s_bar_temp, t_val, LV_ANIM_OFF);
        s_main_cache.temp_bar = t_val;
    }

    snprintf(buf, sizeof(buf), "%.1f %%", snap.telemetry.humidity);
    if (force || strcmp(buf, s_main_cache.humi_str) != 0) {
        lv_label_set_text(s_lbl_humi_val, buf);
        strncpy(s_main_cache.humi_str, buf, sizeof(s_main_cache.humi_str) - 1);
        s_main_cache.humi_str[sizeof(s_main_cache.humi_str) - 1] = '\0';
    }
    int32_t h_val = (int32_t)snap.telemetry.humidity;
    if (h_val < 0) h_val = 0;
    if (h_val > 100) h_val = 100;
    if (force || h_val != s_main_cache.humi_bar) {
        lv_bar_set_value(s_bar_humi, h_val, LV_ANIM_OFF);
        s_main_cache.humi_bar = h_val;
    }

    snprintf(buf, sizeof(buf), "%.0f lx", snap.telemetry.light_lux);
    if (force || strcmp(buf, s_main_cache.light_str) != 0) {
        lv_label_set_text(s_lbl_light_val, buf);
        strncpy(s_main_cache.light_str, buf, sizeof(s_main_cache.light_str) - 1);
        s_main_cache.light_str[sizeof(s_main_cache.light_str) - 1] = '\0';
    }
    int32_t l_val = (int32_t)snap.telemetry.light_lux;
    if (l_val < 0) l_val = 0;
    if (l_val > 1000) l_val = 1000;
    if (force || l_val != s_main_cache.light_bar) {
        lv_bar_set_value(s_bar_light, l_val, LV_ANIM_OFF);
        s_main_cache.light_bar = l_val;
    }

    /* Flash Cache & Publish Count (dirty-checked) */
    snprintf(buf, sizeof(buf), "Cache:%lu  Pub:%lu  BF:%lu",
             (unsigned long)snap.cache_pending,
             (unsigned long)snap.mqtt_pub_cnt,
             (unsigned long)snap.cache_drained);
    if (force || strcmp(buf, s_main_cache.cache_str) != 0) {
        lv_label_set_text(s_lbl_cache, buf);
        strncpy(s_main_cache.cache_str, buf, sizeof(s_main_cache.cache_str) - 1);
        s_main_cache.cache_str[sizeof(s_main_cache.cache_str) - 1] = '\0';
    }
    bool cache_warn = (snap.cache_pending > 0);
    if (force || cache_warn != s_main_cache.cache_warn) {
        lv_obj_set_style_text_color(s_lbl_cache, cache_warn ? COL_AMBER : COL_GREEN, 0);
        s_main_cache.cache_warn = cache_warn;
    }

    /* IP + Idle Sleep Countdown (dirty-checked) */
    char ip_str[20];
    net_mqtt_get_ip_str(ip_str, sizeof(ip_str));
    snprintf(buf, sizeof(buf), "IP:%s  Sleep:%ds", ip_str, get_sleep_remain_sec());
    if (force || strcmp(buf, s_main_cache.ip_sleep_str) != 0) {
        lv_label_set_text(s_lbl_ip_sleep, buf);
        strncpy(s_main_cache.ip_sleep_str, buf, sizeof(s_main_cache.ip_sleep_str) - 1);
        s_main_cache.ip_sleep_str[sizeof(s_main_cache.ip_sleep_str) - 1] = '\0';
    }

    s_main_cache.initialized = true;
}

static void refresh_syslog_screen_locked(void)
{
    uint32_t total = edge_syslog_count();
    if (total == 0) {
        s_syslog_offset = 0;
    } else if (s_syslog_offset >= total) {
        s_syslog_offset = (total > SYSLOG_PAGE_ROWS) ? (total - SYSLOG_PAGE_ROWS) : 0;
    }

    edge_syslog_record_t recs[SYSLOG_PAGE_ROWS];
    size_t count = edge_syslog_read_reverse(s_syslog_offset, recs, SYSLOG_PAGE_ROWS);
    bool force = !s_syslog_cache.initialized;

    char buf[64];
    if (count > 0) {
        snprintf(buf, sizeof(buf), "#%lu-%lu / %lu",
                 (unsigned long)(s_syslog_offset + 1),
                 (unsigned long)(s_syslog_offset + count),
                 (unsigned long)total);
    } else {
        snprintf(buf, sizeof(buf), "0 / %lu", (unsigned long)total);
    }
    if (force || strcmp(buf, s_syslog_cache.range_str) != 0) {
        lv_label_set_text(s_lbl_log_range, buf);
        strncpy(s_syslog_cache.range_str, buf, sizeof(s_syslog_cache.range_str) - 1);
        s_syslog_cache.range_str[sizeof(s_syslog_cache.range_str) - 1] = '\0';
    }

    for (int i = 0; i < SYSLOG_PAGE_ROWS; i++) {
        if ((size_t)i < count) {
            const char *lvl_str = "INFO";
            lv_color_t  lvl_col = COL_GREEN;
            int         lvl_id  = (int)recs[i].level;
            if (recs[i].level == GW_LOG_WARN) {
                lvl_str = "WARN";
                lvl_col = COL_AMBER;
            } else if (recs[i].level == GW_LOG_ERROR) {
                lvl_str = "ERR ";
                lvl_col = COL_RED;
            }

            uint32_t sec = recs[i].timestamp_ms / 1000U;
            uint32_t min = (sec / 60U) % 100U;
            uint32_t rem = sec % 60U;
            uint32_t dsec = (recs[i].timestamp_ms % 1000U) / 100U;

            snprintf(buf, sizeof(buf), "[%s]  %02lu:%02lu.%lu",
                     lvl_str, (unsigned long)min, (unsigned long)rem, (unsigned long)dsec);
            if (force || strcmp(buf, s_syslog_cache.tag_str[i]) != 0) {
                lv_label_set_text(s_lbl_log_tags[i], buf);
                strncpy(s_syslog_cache.tag_str[i], buf, sizeof(s_syslog_cache.tag_str[i]) - 1);
                s_syslog_cache.tag_str[i][sizeof(s_syslog_cache.tag_str[i]) - 1] = '\0';
            }
            if (force || lvl_id != s_syslog_cache.tag_lvl[i]) {
                lv_obj_set_style_text_color(s_lbl_log_tags[i], lvl_col, 0);
                s_syslog_cache.tag_lvl[i] = lvl_id;
            }
            if (force || strcmp(recs[i].msg, s_syslog_cache.msg_str[i]) != 0) {
                lv_label_set_text(s_lbl_log_rows[i], recs[i].msg);
                strncpy(s_syslog_cache.msg_str[i], recs[i].msg, sizeof(s_syslog_cache.msg_str[i]) - 1);
                s_syslog_cache.msg_str[i][sizeof(s_syslog_cache.msg_str[i]) - 1] = '\0';
            }
        } else {
            if (force || s_syslog_cache.tag_str[i][0] != '\0') {
                lv_label_set_text(s_lbl_log_tags[i], "");
                s_syslog_cache.tag_str[i][0] = '\0';
                s_syslog_cache.tag_lvl[i] = -1;
            }
            if (force || s_syslog_cache.msg_str[i][0] != '\0') {
                lv_label_set_text(s_lbl_log_rows[i], "");
                s_syslog_cache.msg_str[i][0] = '\0';
            }
        }
    }

    snprintf(buf, sizeof(buf), "[P]Main [U/D]Scroll  Sleep:%ds", get_sleep_remain_sec());
    if (force || strcmp(buf, s_syslog_cache.footer_str) != 0) {
        lv_label_set_text(s_lbl_log_footer, buf);
        strncpy(s_syslog_cache.footer_str, buf, sizeof(s_syslog_cache.footer_str) - 1);
        s_syslog_cache.footer_str[sizeof(s_syslog_cache.footer_str) - 1] = '\0';
    }

    s_syslog_cache.initialized = true;
}

static void enter_screen_sleep(void)
{
    if (s_screen_sleeping) return;
    s_screen_sleeping = true;

    ESP_LOGI(TAG, "Idle %ds reached -> screen sleep", CONFIG_GATEWAY_SCREEN_SLEEP_SEC);
    edge_syslog_write(GW_LOG_INFO, "LCD sleep (10s idle)");

    /* Paint pure black frame first so Wokwi ILI9341 visibly turns pitch black */
    if (lvgl_port_lock(200)) {
        lv_screen_load(s_scr_sleep);
        lvgl_port_unlock();
    }
    vTaskDelay(pdMS_TO_TICKS(80));

    set_backlight(false);
    esp_lcd_panel_disp_on_off(s_panel_handle, false);
}

static void wake_screen(void)
{
    s_last_activity_us = esp_timer_get_time();
    if (!s_screen_sleeping) return;

    s_screen_sleeping = false;
    ESP_LOGI(TAG, "User activity -> screen wake up");
    edge_syslog_write(GW_LOG_INFO, "LCD wake up");

    esp_lcd_panel_disp_on_off(s_panel_handle, true);
    set_backlight(true);

    if (lvgl_port_lock(200)) {
        if (s_active_page == UI_PAGE_MAIN) {
            lv_screen_load(s_scr_main);
            refresh_main_screen_locked();
        } else {
            lv_screen_load(s_scr_syslog);
            refresh_syslog_screen_locked();
        }
        lvgl_port_unlock();
    }
}

void gateway_ui_wake(void)
{
    wake_screen();
}

void gateway_ui_update_state(const gateway_ui_state_t *state)
{
    if (!state || !s_state_mutex) return;
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    s_state = *state;
    xSemaphoreGive(s_state_mutex);
}

uint32_t gateway_ui_get_ctrl_stack_hwm_bytes(void)
{
    if (!s_ui_ctrl_task) {
        return 0;
    }
    return (uint32_t)(uxTaskGetStackHighWaterMark(s_ui_ctrl_task) * sizeof(StackType_t));
}

static void IRAM_ATTR btn_isr_handler(void *arg)
{
    uint32_t bit = (uint32_t)(uintptr_t)arg;
    TaskHandle_t task = s_ui_ctrl_task;
    if (task != NULL) {
        BaseType_t hpw = pdFALSE;
        xTaskNotifyFromISR(task, bit, eSetBits, &hpw);
        if (hpw == pdTRUE) {
            portYIELD_FROM_ISR();
        }
    }
}

static void init_input_gpios(void)
{
    uint64_t mask = 0;
#if CONFIG_GATEWAY_BTN_PAGE_PIN >= 0
    mask |= (1ULL << CONFIG_GATEWAY_BTN_PAGE_PIN);
#endif
#if CONFIG_GATEWAY_BTN_UP_PIN >= 0
    mask |= (1ULL << CONFIG_GATEWAY_BTN_UP_PIN);
#endif
#if CONFIG_GATEWAY_BTN_DOWN_PIN >= 0
    mask |= (1ULL << CONFIG_GATEWAY_BTN_DOWN_PIN);
#endif
#if CONFIG_GATEWAY_SIM_OFFLINE_SW_PIN >= 0
    mask |= (1ULL << CONFIG_GATEWAY_SIM_OFFLINE_SW_PIN);
#endif

    if (mask != 0) {
        gpio_config_t io_cfg = {
            .pin_bit_mask = mask,
            .mode         = GPIO_MODE_INPUT,
            .pull_up_en   = GPIO_PULLUP_ENABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type    = GPIO_INTR_NEGEDGE,
        };
        ESP_ERROR_CHECK(gpio_config(&io_cfg));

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
                                             (void *)(uintptr_t)BTN_BIT_PAGE));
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

static bool debounce_accept(int64_t now_us, int64_t *last_trigger_us)
{
    if (*last_trigger_us != 0 && (now_us - *last_trigger_us) < BTN_DEBOUNCE_US) {
        return false;
    }
    *last_trigger_us = now_us;
    return true;
}

static void ui_ctrl_task(void *arg)
{
    (void)arg;
    int64_t last_net_us     = 0;
    int64_t last_page_us    = 0;
    int64_t last_up_us      = 0;
    int64_t last_down_us    = 0;
    int64_t last_refresh_us = 0;

    while (1) {
        uint32_t notify_bits = 0;
        (void)xTaskNotifyWait(0, 0xFFFFFFFFU, &notify_bits, pdMS_TO_TICKS(100));
        int64_t now_us = esp_timer_get_time();

        /* 1. Pushbutton: NET OFF/ON (toggle simulated offline/online) */
#if CONFIG_GATEWAY_SIM_OFFLINE_SW_PIN >= 0
        if ((notify_bits & BTN_BIT_NET) && debounce_accept(now_us, &last_net_us)) {
            wake_screen();
            bool next_offline = !net_mqtt_is_sim_offline();
            net_mqtt_set_sim_offline(next_offline);
            if (lvgl_port_lock(200)) {
                if (s_active_page == UI_PAGE_MAIN) {
                    refresh_main_screen_locked();
                } else {
                    refresh_syslog_screen_locked();
                }
                lvgl_port_unlock();
            }
        }
#endif

        /* 2. Pushbutton: PAGE / WAKE */
#if CONFIG_GATEWAY_BTN_PAGE_PIN >= 0
        if ((notify_bits & BTN_BIT_PAGE) && debounce_accept(now_us, &last_page_us)) {
            if (s_screen_sleeping) {
                wake_screen();
            } else {
                s_last_activity_us = now_us;
                s_active_page = (s_active_page == UI_PAGE_MAIN) ? UI_PAGE_SYSLOG : UI_PAGE_MAIN;
                if (s_active_page == UI_PAGE_SYSLOG) {
                    s_syslog_offset = 0; /* Jump to newest entries */
                }
                if (lvgl_port_lock(200)) {
                    if (s_active_page == UI_PAGE_MAIN) {
                        lv_screen_load(s_scr_main);
                        refresh_main_screen_locked();
                    } else {
                        lv_screen_load(s_scr_syslog);
                        refresh_syslog_screen_locked();
                    }
                    lvgl_port_unlock();
                }
                ESP_LOGI(TAG, "Switched UI page -> %s",
                         (s_active_page == UI_PAGE_MAIN) ? "MAIN" : "SYSLOG");
            }
        }
#endif

        /* 3. Pushbutton: LOG UP (toward newer entries) */
#if CONFIG_GATEWAY_BTN_UP_PIN >= 0
        if ((notify_bits & BTN_BIT_UP) && debounce_accept(now_us, &last_up_us)) {
            if (s_screen_sleeping) {
                wake_screen();
            } else {
                s_last_activity_us = now_us;
                if (s_active_page == UI_PAGE_SYSLOG) {
                    if (s_syslog_offset >= 3) {
                        s_syslog_offset -= 3;
                    } else {
                        s_syslog_offset = 0;
                    }
                    if (lvgl_port_lock(200)) {
                        refresh_syslog_screen_locked();
                        lvgl_port_unlock();
                    }
                }
            }
        }
#endif

        /* 4. Pushbutton: LOG DOWN (toward older entries) */
#if CONFIG_GATEWAY_BTN_DOWN_PIN >= 0
        if ((notify_bits & BTN_BIT_DOWN) && debounce_accept(now_us, &last_down_us)) {
            if (s_screen_sleeping) {
                wake_screen();
            } else {
                s_last_activity_us = now_us;
                if (s_active_page == UI_PAGE_SYSLOG) {
                    uint32_t total = edge_syslog_count();
                    if (total > SYSLOG_PAGE_ROWS) {
                        uint32_t max_off = total - SYSLOG_PAGE_ROWS;
                        s_syslog_offset += 3;
                        if (s_syslog_offset > max_off) {
                            s_syslog_offset = max_off;
                        }
                    }
                    if (lvgl_port_lock(200)) {
                        refresh_syslog_screen_locked();
                        lvgl_port_unlock();
                    }
                }
            }
        }
#endif

        /* 5. Check Idle Screen Sleep Timeout */
        if (!s_screen_sleeping &&
            (now_us - s_last_activity_us) >= ((int64_t)CONFIG_GATEWAY_SCREEN_SLEEP_SEC * 1000000LL)) {
            enter_screen_sleep();
        }

        /* 6. Periodic Dirty-Checked UI Data Refresh (every 500ms while awake) */
        if (!s_screen_sleeping && (now_us - last_refresh_us) >= 500000LL) {
            last_refresh_us = now_us;
            if (lvgl_port_lock(100)) {
                if (s_active_page == UI_PAGE_MAIN) {
                    refresh_main_screen_locked();
                } else {
                    refresh_syslog_screen_locked();
                }
                lvgl_port_unlock();
            }
        }
    }
}

esp_err_t gateway_ui_init(void)
{
    s_state_mutex = xSemaphoreCreateMutex();
    if (!s_state_mutex) {
        return ESP_ERR_NO_MEM;
    }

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
    set_backlight(true);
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

    /* 6. Build Screens */
    if (lvgl_port_lock(0)) {
        build_main_screen();
        build_syslog_screen();
        build_sleep_screen();
        lv_screen_load(s_scr_main);
        lvgl_port_unlock();
    }

    /* 7. Start UI Control Task before arming GPIO edge interrupts */
    s_last_activity_us = esp_timer_get_time();
    xTaskCreatePinnedToCore(ui_ctrl_task, "ui_ctrl", 4096, NULL, 3, &s_ui_ctrl_task, 1);
    init_input_gpios();

    ESP_LOGI(TAG, "ILI9341 LVGL UI ready (240x320, pclk=%dMHz, dbl_buf=%d, sleep=%ds)",
             CONFIG_GATEWAY_LCD_PIXEL_CLOCK_MHZ,
             use_double_buf ? 1 : 0,
             CONFIG_GATEWAY_SCREEN_SLEEP_SEC);
    edge_syslog_write(GW_LOG_INFO, "LVGL ILI9341 ready");
    return ESP_OK;
}
