#include "gateway_ui.h"
#include "ui_internal.h"
#include "edge_storage.h"

#include "esp_log.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "freertos/semphr.h"

static const char *TAG = "gateway_ui";

/* Task & state synchronization */
static TaskHandle_t                       s_ui_ctrl_task          = NULL;
static SemaphoreHandle_t                  s_state_mutex           = NULL;
static gateway_ui_state_t                 s_state                 = {0};
static gateway_ui_toggle_sim_offline_cb_t s_toggle_sim_offline_cb = NULL;
static gateway_ui_maint_window_cb_t       s_maint_window_cb       = NULL;
static bool                               s_passkey_visible       = false;
static uint32_t                           s_passkey_value         = 0U;

/* UI page & sleep state */
static ui_page_t s_active_page      = UI_PAGE_MAIN;
static uint32_t  s_syslog_offset    = 0;
static bool      s_screen_sleeping  = false;
static int64_t   s_last_activity_us = 0;

/* LVGL screen handles */
static lv_obj_t *s_scr_main   = NULL;
static lv_obj_t *s_scr_syslog = NULL;
static lv_obj_t *s_scr_sleep  = NULL;

static void build_sleep_screen(void)
{
    s_scr_sleep = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s_scr_sleep, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_scr_sleep, LV_OPA_COVER, 0);
    lv_obj_clear_flag(s_scr_sleep, LV_OBJ_FLAG_SCROLLABLE);
}

void ui_get_state_snapshot(gateway_ui_state_t *out)
{
    if (!out || !s_state_mutex) {
        return;
    }
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    *out = s_state;
    xSemaphoreGive(s_state_mutex);
}

int ui_get_sleep_remain_sec(void)
{
#if CONFIG_GATEWAY_SCREEN_SLEEP_SEC <= 0
    return -1;
#else
    int64_t elapsed_sec = (esp_timer_get_time() - s_last_activity_us) / 1000000LL;
    int remain = CONFIG_GATEWAY_SCREEN_SLEEP_SEC - (int)elapsed_sec;
    return (remain > 0) ? remain : 0;
#endif
}

static void refresh_active_screen(uint32_t lock_timeout_ms)
{
    if (s_active_page == UI_PAGE_MAIN) {
        if (lvgl_port_lock(lock_timeout_ms)) {
            ui_screen_main_refresh_locked();
            lvgl_port_unlock();
        }
    } else {
        /* Read Flash syslog snapshot outside lvgl_port_lock to prevent LVGL <-> Flash lock nesting */
        ui_syslog_snapshot_t snap;
        ui_screen_syslog_fetch_snapshot(&s_syslog_offset, &snap);
        if (lvgl_port_lock(lock_timeout_ms)) {
            ui_screen_syslog_render_locked(&snap);
            lvgl_port_unlock();
        }
    }
}

static void load_and_refresh_active_screen(uint32_t lock_timeout_ms)
{
    if (s_active_page == UI_PAGE_MAIN) {
        if (lvgl_port_lock(lock_timeout_ms)) {
            lv_screen_load(s_scr_main);
            ui_screen_main_refresh_locked();
            lvgl_port_unlock();
        }
    } else {
        ui_syslog_snapshot_t snap;
        ui_screen_syslog_fetch_snapshot(&s_syslog_offset, &snap);
        if (lvgl_port_lock(lock_timeout_ms)) {
            lv_screen_load(s_scr_syslog);
            ui_screen_syslog_render_locked(&snap);
            lvgl_port_unlock();
        }
    }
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

    ui_bsp_set_backlight(false);
    (void)ui_bsp_panel_disp_on_off(false);
}

static void wake_screen(void)
{
    s_last_activity_us = esp_timer_get_time();
    if (!s_screen_sleeping) return;

    s_screen_sleeping = false;
    ESP_LOGI(TAG, "User activity -> screen wake up");
    edge_syslog_write(GW_LOG_INFO, "LCD wake up");

    (void)ui_bsp_panel_disp_on_off(true);
    ui_bsp_set_backlight(true);

    load_and_refresh_active_screen(200);
}

void gateway_ui_wake(void)
{
    wake_screen();
}

void ui_post_btn_event(uint32_t btn_bit)
{
    if (s_ui_ctrl_task) {
        (void)xTaskNotify(s_ui_ctrl_task, btn_bit, eSetBits);
    }
}

void gateway_ui_set_toggle_sim_offline_cb(gateway_ui_toggle_sim_offline_cb_t cb)
{
    if (s_state_mutex) {
        xSemaphoreTake(s_state_mutex, portMAX_DELAY);
        s_toggle_sim_offline_cb = cb;
        xSemaphoreGive(s_state_mutex);
    } else {
        s_toggle_sim_offline_cb = cb;
    }
}

void gateway_ui_set_maint_window_cb(gateway_ui_maint_window_cb_t cb)
{
    if (s_state_mutex) {
        xSemaphoreTake(s_state_mutex, portMAX_DELAY);
        s_maint_window_cb = cb;
        xSemaphoreGive(s_state_mutex);
    } else {
        s_maint_window_cb = cb;
    }
}

void gateway_ui_show_passkey(uint32_t passkey)
{
    if (s_state_mutex) {
        xSemaphoreTake(s_state_mutex, portMAX_DELAY);
        s_passkey_visible = true;
        s_passkey_value   = passkey % 1000000U;
        xSemaphoreGive(s_state_mutex);
    } else {
        s_passkey_visible = true;
        s_passkey_value   = passkey % 1000000U;
    }
    ui_post_btn_event(BTN_BIT_PASSKEY_UPDATE);
}

void gateway_ui_clear_passkey(void)
{
    if (s_state_mutex) {
        xSemaphoreTake(s_state_mutex, portMAX_DELAY);
        s_passkey_visible = false;
        s_passkey_value   = 0U;
        xSemaphoreGive(s_state_mutex);
    } else {
        s_passkey_visible = false;
        s_passkey_value   = 0U;
    }
    ui_post_btn_event(BTN_BIT_PASSKEY_UPDATE);
}

void gateway_ui_update_state(const gateway_ui_state_t *state)
{
    if (!state || !s_state_mutex) return;
    bool urgent_change = false;
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    if (s_state.ble_window != state->ble_window ||
        s_state.ble_connected != state->ble_connected ||
        s_state.prov_active != state->prov_active ||
        s_state.sim_offline != state->sim_offline ||
        s_state.mqtt_connected != state->mqtt_connected) {
        urgent_change = true;
    }
    s_state = *state;
    xSemaphoreGive(s_state_mutex);
    if (urgent_change) {
        ui_post_btn_event(BTN_BIT_STATE_UPDATE);
    }
}

uint32_t gateway_ui_get_ctrl_stack_hwm_bytes(void)
{
    if (!s_ui_ctrl_task) {
        return 0;
    }
    return (uint32_t)(uxTaskGetStackHighWaterMark(s_ui_ctrl_task) * sizeof(StackType_t));
}

static void handle_page_short_press(int64_t now_us)
{
    if (s_screen_sleeping) {
        wake_screen();
    } else {
        s_last_activity_us = now_us;
        s_active_page = (s_active_page == UI_PAGE_MAIN) ? UI_PAGE_SYSLOG : UI_PAGE_MAIN;
        if (s_active_page == UI_PAGE_SYSLOG) {
            s_syslog_offset = 0; /* Jump to newest entries */
        }
        load_and_refresh_active_screen(200);
        ESP_LOGI(TAG, "Switched UI page -> %s",
                 (s_active_page == UI_PAGE_MAIN) ? "MAIN" : "SYSLOG");
    }
}

static void ui_ctrl_task(void *arg)
{
    (void)arg;
    esp_err_t wdt_err = esp_task_wdt_add(NULL);
    if (wdt_err != ESP_OK) {
        ESP_LOGW(TAG, "esp_task_wdt_add(ui_ctrl) failed: %s", esp_err_to_name(wdt_err));
    }
    int64_t last_net_us        = 0;
    int64_t last_page_touch_us = 0;
    int64_t last_page_edge_us  = 0;
    int64_t last_up_us         = 0;
    int64_t last_down_us       = 0;
    int64_t last_refresh_us    = 0;

    bool    page_pressed        = false;
    bool    page_long_fired     = false;
    int64_t page_press_start_us = 0;
    bool    passkey_active      = false;

    while (1) {
        (void)esp_task_wdt_reset();
        uint32_t notify_bits = 0;
        (void)xTaskNotifyWait(0, 0xFFFFFFFFU, &notify_bits, pdMS_TO_TICKS(100));
        (void)esp_task_wdt_reset();
        int64_t now_us = esp_timer_get_time();

        /* 0. Touch wake / activity heartbeat */
        if (notify_bits & BTN_BIT_TOUCH_WAKE) {
            wake_screen();
        }

        /* 0.5. Passkey overlay update from Core 0 (preserves lvgl_port_lock -> s_state_mutex order) */
        if (notify_bits & BTN_BIT_PASSKEY_UPDATE) {
            bool pk_show = false;
            uint32_t pk_val = 0U;
            if (s_state_mutex) {
                xSemaphoreTake(s_state_mutex, portMAX_DELAY);
                pk_show = s_passkey_visible;
                pk_val  = s_passkey_value;
                xSemaphoreGive(s_state_mutex);
            }
            passkey_active = pk_show;
            if (pk_show) {
                wake_screen();
            }
            if (lvgl_port_lock(200)) {
                ui_screen_main_set_passkey_locked(pk_show, pk_val);
                lvgl_port_unlock();
            }
        }

        /* 1. Pushbutton: NET OFF/ON (toggle simulated offline/online) */
#if CONFIG_GATEWAY_SIM_OFFLINE_SW_PIN >= 0
        if ((notify_bits & BTN_BIT_NET) && ui_bsp_debounce_accept(now_us, &last_net_us)) {
            wake_screen();
            gateway_ui_toggle_sim_offline_cb_t toggle_cb = NULL;
            if (s_state_mutex) {
                xSemaphoreTake(s_state_mutex, portMAX_DELAY);
                toggle_cb = s_toggle_sim_offline_cb;
                xSemaphoreGive(s_state_mutex);
            } else {
                toggle_cb = s_toggle_sim_offline_cb;
            }
            if (toggle_cb) {
                bool next_offline = toggle_cb();
                if (s_state_mutex) {
                    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
                    s_state.sim_offline = next_offline;
                    xSemaphoreGive(s_state_mutex);
                }
            }
            refresh_active_screen(200);
        }
#endif

        /* 2. Touch button: immediate PAGE switch / wake */
        if ((notify_bits & BTN_BIT_PAGE) && ui_bsp_debounce_accept(now_us, &last_page_touch_us)) {
            handle_page_short_press(now_us);
        }

        /* 2.5. Physical PAGE button: release short-press (<3s) vs 3s hold maintenance window */
#if CONFIG_GATEWAY_BTN_PAGE_PIN >= 0
        {
            int page_lvl = ui_bsp_read_page_btn_level();
            if (page_lvl == 0) {
                if (!page_pressed) {
                    if (ui_bsp_debounce_accept(now_us, &last_page_edge_us)) {
                        page_pressed        = true;
                        page_long_fired     = false;
                        page_press_start_us = now_us;
                    }
                } else if (!page_long_fired &&
                           (now_us - page_press_start_us) >= BTN_PAGE_LONG_PRESS_US) {
                    page_long_fired = true;
                    wake_screen();
                    gateway_ui_maint_window_cb_t maint_cb = NULL;
                    if (s_state_mutex) {
                        xSemaphoreTake(s_state_mutex, portMAX_DELAY);
                        maint_cb = s_maint_window_cb;
                        xSemaphoreGive(s_state_mutex);
                    } else {
                        maint_cb = s_maint_window_cb;
                    }
                    ESP_LOGI(TAG, "PAGE long press (3s) -> trigger physical maintenance window");
                    if (maint_cb) {
                        maint_cb();
                    }
                }
            } else if (page_pressed) {
                if (ui_bsp_debounce_accept(now_us, &last_page_edge_us)) {
                    bool was_long = page_long_fired;
                    page_pressed    = false;
                    page_long_fired = false;
                    if (!was_long) {
                        handle_page_short_press(now_us);
                    }
                }
            }
        }
#endif

        /* 3. Pushbutton: LOG UP (toward newer entries) */
#if CONFIG_GATEWAY_BTN_UP_PIN >= 0
        if ((notify_bits & BTN_BIT_UP) && ui_bsp_debounce_accept(now_us, &last_up_us)) {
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
                    refresh_active_screen(200);
                }
            }
        }
#endif

        /* 4. Pushbutton: LOG DOWN (toward older entries) */
#if CONFIG_GATEWAY_BTN_DOWN_PIN >= 0
        if ((notify_bits & BTN_BIT_DOWN) && ui_bsp_debounce_accept(now_us, &last_down_us)) {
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
                    refresh_active_screen(200);
                }
            }
        }
#endif

        /* 5. Check Idle Screen Sleep Timeout (0 = never sleep; paused while Passkey shown) */
        if (passkey_active) {
            s_last_activity_us = now_us;
        }
        if (!s_screen_sleeping &&
            !passkey_active &&
            (CONFIG_GATEWAY_SCREEN_SLEEP_SEC > 0) &&
            (now_us - s_last_activity_us) >= ((int64_t)CONFIG_GATEWAY_SCREEN_SLEEP_SEC * 1000000LL)) {
            enter_screen_sleep();
        }

        /* 6. Immediate or Periodic Dirty-Checked UI Data Refresh (every 500ms while awake) */
        if (!s_screen_sleeping &&
            ((notify_bits & BTN_BIT_STATE_UPDATE) || (now_us - last_refresh_us) >= 500000LL)) {
            last_refresh_us = now_us;
            refresh_active_screen(100);
        }
    }
}

esp_err_t gateway_ui_init(void)
{
    s_state_mutex = xSemaphoreCreateMutex();
    if (!s_state_mutex) {
        return ESP_ERR_NO_MEM;
    }

    lv_display_t *disp = NULL;
    esp_err_t err = ui_bsp_display_init(&disp);
    if (err != ESP_OK) {
        return err;
    }

    (void)ui_touch_xpt2046_init(disp);

    /* Build Screens */
    if (lvgl_port_lock(0)) {
        s_scr_main   = ui_screen_main_build();
        s_scr_syslog = ui_screen_syslog_build();
        build_sleep_screen();
        lv_screen_load(s_scr_main);
        lvgl_port_unlock();
    }

    /* Start UI Control Task before arming GPIO edge interrupts */
    s_last_activity_us = esp_timer_get_time();
    xTaskCreatePinnedToCore(ui_ctrl_task, "ui_ctrl", 4096, NULL, 3, &s_ui_ctrl_task, 1);
    ui_bsp_buttons_init(s_ui_ctrl_task);

    ESP_LOGI(TAG, "Gateway UI ready (sleep=%ds)", CONFIG_GATEWAY_SCREEN_SLEEP_SEC);
    edge_syslog_write(GW_LOG_INFO, "LVGL ILI9341 ready");
    return ESP_OK;
}
