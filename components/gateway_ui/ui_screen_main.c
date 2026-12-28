#include "ui_internal.h"

#include <stdio.h>
#include <string.h>

typedef enum {
    NET_BADGE_INIT = 0,
    NET_BADGE_SIM_OFF,
    NET_BADGE_MQTT_ON,
    NET_BADGE_MQTT_WAIT,
    NET_BADGE_WIFI_WAIT,
} net_badge_state_t;

typedef enum {
    BLE_BADGE_HIDDEN = 0,
    BLE_BADGE_PROV,
    BLE_BADGE_PHY,
    BLE_BADGE_REM,
    BLE_BADGE_ON,
} ble_badge_state_t;

typedef struct {
    bool              initialized;
    net_badge_state_t badge;
    ble_badge_state_t ble_badge;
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

static main_render_cache_t s_main_cache = {0};

static lv_obj_t *s_scr_main      = NULL;
static lv_obj_t *s_lbl_net_badge = NULL;
static lv_obj_t *s_lbl_ble_badge = NULL;
static lv_obj_t *s_lbl_temp_val  = NULL;
static lv_obj_t *s_bar_temp      = NULL;
static lv_obj_t *s_lbl_humi_val  = NULL;
static lv_obj_t *s_bar_humi      = NULL;
static lv_obj_t *s_lbl_light_val = NULL;
static lv_obj_t *s_bar_light     = NULL;
static lv_obj_t *s_lbl_cache     = NULL;
static lv_obj_t *s_lbl_ip_sleep  = NULL;
static lv_obj_t *s_passkey_mask  = NULL;
static lv_obj_t *s_lbl_passkey   = NULL;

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

#if CONFIG_GATEWAY_TOUCH_ENABLE
static void on_touch_btn_clicked(lv_event_t *e)
{
    uint32_t btn_bit = (uint32_t)(uintptr_t)lv_event_get_user_data(e);
    ui_post_btn_event(btn_bit);
}

static void create_footer_btn(lv_obj_t *parent, int32_t x, int32_t w, const char *text, uint32_t btn_bit)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_size(btn, w, 22);
    lv_obj_set_pos(btn, x, 295);
    lv_obj_set_style_bg_color(btn, COL_TOPBAR, 0);
    lv_obj_set_style_bg_color(btn, COL_CYAN, LV_STATE_PRESSED);
    lv_obj_set_style_border_color(btn, COL_BORDER, 0);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_radius(btn, 5, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_add_event_cb(btn, on_touch_btn_clicked, LV_EVENT_CLICKED, (void *)(uintptr_t)btn_bit);

    lv_obj_t *lbl = lv_label_create(btn);
    lv_label_set_text(lbl, text);
    lv_obj_center(lbl);
    lv_obj_set_style_text_font(lbl, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(lbl, COL_TEXT_MAIN, 0);
}
#endif

lv_obj_t *ui_screen_main_build(void)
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
    lv_label_set_text(lbl_brand, "ESP32-S3");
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

    s_lbl_ble_badge = lv_label_create(topbar);
    lv_label_set_text(s_lbl_ble_badge, "");
    lv_obj_set_style_text_font(s_lbl_ble_badge, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(s_lbl_ble_badge, COL_TEXT_MAIN, 0);
    lv_obj_set_style_bg_color(s_lbl_ble_badge, COL_CYAN, 0);
    lv_obj_set_style_bg_opa(s_lbl_ble_badge, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_hor(s_lbl_ble_badge, 5, 0);
    lv_obj_set_style_pad_ver(s_lbl_ble_badge, 2, 0);
    lv_obj_set_style_radius(s_lbl_ble_badge, 4, 0);
    lv_obj_align_to(s_lbl_ble_badge, s_lbl_net_badge, LV_ALIGN_OUT_LEFT_MID, -4, 0);
    lv_obj_set_hidden(s_lbl_ble_badge, true);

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

    /* Bottom Footer Hint / Touch Buttons */
#if CONFIG_GATEWAY_TOUCH_ENABLE
    create_footer_btn(s_scr_main, 8,   108, "Syslog",     BTN_BIT_PAGE);
    create_footer_btn(s_scr_main, 124, 108, "Net Off/On", BTN_BIT_NET);
#else
    lv_obj_t *footer = lv_label_create(s_scr_main);
    lv_label_set_text(footer, "[P] Syslog    [N] Net Off/On");
    lv_obj_align(footer, LV_ALIGN_BOTTOM_MID, 0, -5);
    lv_obj_set_style_text_font(footer, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(footer, lv_color_hex(0x64748B), 0);
#endif

    return s_scr_main;
}

void ui_screen_main_refresh_locked(void)
{
    gateway_ui_state_t snap;
    ui_get_state_snapshot(&snap);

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
    bool net_badge_changed = (force || badge != s_main_cache.badge);
    if (net_badge_changed) {
        lv_label_set_text(s_lbl_net_badge, badge_text);
        lv_obj_set_style_bg_color(s_lbl_net_badge, badge_col, 0);
        lv_obj_align(s_lbl_net_badge, LV_ALIGN_RIGHT_MID, -8, 0);
        s_main_cache.badge = badge;
    }

    /* Secondary BLE / Provisioning Badge (side-by-side left of net badge, hidden when idle) */
    ble_badge_state_t ble_badge = BLE_BADGE_HIDDEN;
    const char *ble_text = "";
    lv_color_t  ble_col  = COL_CYAN;
    if (snap.prov_active) {
        ble_badge = BLE_BADGE_PROV;
        ble_text  = "PROV...";
        ble_col   = COL_CYAN;
    } else if (snap.ble_window == 2U) {
        ble_badge = BLE_BADGE_PHY;
        ble_text  = "BLE PHY";
        ble_col   = COL_AMBER;
    } else if (snap.ble_window == 1U) {
        ble_badge = BLE_BADGE_REM;
        ble_text  = "BLE REM";
        ble_col   = COL_CYAN;
    } else if (snap.ble_connected) {
        ble_badge = BLE_BADGE_ON;
        ble_text  = "BLE ON";
        ble_col   = COL_GREEN;
    }
    if (force || ble_badge != s_main_cache.ble_badge || net_badge_changed) {
        if (ble_badge == BLE_BADGE_HIDDEN) {
            lv_obj_set_hidden(s_lbl_ble_badge, true);
        } else {
            lv_label_set_text(s_lbl_ble_badge, ble_text);
            lv_obj_set_style_bg_color(s_lbl_ble_badge, ble_col, 0);
            lv_obj_set_hidden(s_lbl_ble_badge, false);
            lv_obj_align_to(s_lbl_ble_badge, s_lbl_net_badge, LV_ALIGN_OUT_LEFT_MID, -4, 0);
        }
        s_main_cache.ble_badge = ble_badge;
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
    const char *ip_str = (snap.ip_str[0] != '\0') ? snap.ip_str : "0.0.0.0";
    int sleep_rem = ui_get_sleep_remain_sec();
    if (sleep_rem < 0) {
        snprintf(buf, sizeof(buf), "IP:%s  Sleep:OFF", ip_str);
    } else {
        snprintf(buf, sizeof(buf), "IP:%s  Sleep:%ds", ip_str, sleep_rem);
    }
    if (force || strcmp(buf, s_main_cache.ip_sleep_str) != 0) {
        lv_label_set_text(s_lbl_ip_sleep, buf);
        strncpy(s_main_cache.ip_sleep_str, buf, sizeof(s_main_cache.ip_sleep_str) - 1);
        s_main_cache.ip_sleep_str[sizeof(s_main_cache.ip_sleep_str) - 1] = '\0';
    }

    s_main_cache.initialized = true;
}

void ui_screen_main_set_passkey_locked(bool show, uint32_t passkey)
{
    if (!show) {
        if (s_passkey_mask) {
            lv_obj_set_hidden(s_passkey_mask, true);
        }
        return;
    }

    if (!s_passkey_mask) {
        s_passkey_mask = lv_obj_create(lv_layer_top());
        lv_obj_set_size(s_passkey_mask, LCD_H_RES, LCD_V_RES);
        lv_obj_set_pos(s_passkey_mask, 0, 0);
        lv_obj_set_style_bg_color(s_passkey_mask, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(s_passkey_mask, LV_OPA_70, 0);
        lv_obj_set_style_border_width(s_passkey_mask, 0, 0);
        lv_obj_set_style_radius(s_passkey_mask, 0, 0);
        lv_obj_set_style_pad_all(s_passkey_mask, 0, 0);
        lv_obj_set_scrollable(s_passkey_mask, false);

        lv_obj_t *card = lv_obj_create(s_passkey_mask);
        lv_obj_set_size(card, 212, 136);
        lv_obj_center(card);
        lv_obj_set_style_bg_color(card, COL_TOPBAR, 0);
        lv_obj_set_style_border_color(card, COL_CYAN, 0);
        lv_obj_set_style_border_width(card, 2, 0);
        lv_obj_set_style_radius(card, 10, 0);
        lv_obj_set_style_pad_all(card, 10, 0);
        lv_obj_set_scrollable(card, false);

        lv_obj_t *lbl_hdr = lv_label_create(card);
        lv_label_set_text(lbl_hdr, "BLE PAIRING PASSKEY");
        lv_obj_align(lbl_hdr, LV_ALIGN_TOP_MID, 0, 6);
        lv_obj_set_style_text_font(lbl_hdr, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(lbl_hdr, COL_CYAN, 0);

        s_lbl_passkey = lv_label_create(card);
        lv_label_set_text(s_lbl_passkey, "000000");
        lv_obj_center(s_lbl_passkey);
        lv_obj_set_style_text_font(s_lbl_passkey, &lv_font_montserrat_28, 0);
        lv_obj_set_style_text_color(s_lbl_passkey, COL_YELLOW, 0);

        lv_obj_t *lbl_hint = lv_label_create(card);
        lv_label_set_text(lbl_hint, "Enter code on phone");
        lv_obj_align(lbl_hint, LV_ALIGN_BOTTOM_MID, 0, -6);
        lv_obj_set_style_text_font(lbl_hint, &lv_font_montserrat_12, 0);
        lv_obj_set_style_text_color(lbl_hint, COL_TEXT_MUTED, 0);
    }

    char code_buf[16];
    snprintf(code_buf, sizeof(code_buf), "%06lu", (unsigned long)(passkey % 1000000U));
    lv_label_set_text(s_lbl_passkey, code_buf);
    lv_obj_set_hidden(s_passkey_mask, false);
}
