#include "ui_internal.h"
#include "edge_storage.h"

#include <stdio.h>
#include <string.h>

typedef struct {
    bool initialized;
    char range_str[32];
    char tag_str[SYSLOG_PAGE_ROWS][32];
    int  tag_lvl[SYSLOG_PAGE_ROWS];
    char msg_str[SYSLOG_PAGE_ROWS][56];
    char footer_str[48];
} syslog_render_cache_t;

static syslog_render_cache_t s_syslog_cache = {0};

static lv_obj_t *s_scr_syslog     = NULL;
static lv_obj_t *s_lbl_log_range  = NULL;
#if !CONFIG_GATEWAY_TOUCH_ENABLE
static lv_obj_t *s_lbl_log_footer = NULL;
#endif
static lv_obj_t *s_lbl_log_rows[SYSLOG_PAGE_ROWS];
static lv_obj_t *s_lbl_log_tags[SYSLOG_PAGE_ROWS];

#if CONFIG_GATEWAY_TOUCH_ENABLE
static void on_syslog_touch_btn(lv_event_t *e)
{
    uint32_t btn_bit = (uint32_t)(uintptr_t)lv_event_get_user_data(e);
    ui_post_btn_event(btn_bit);
}

static void create_syslog_btn(lv_obj_t *parent, int32_t x, int32_t w, const char *text, uint32_t btn_bit)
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
    lv_obj_add_event_cb(btn, on_syslog_touch_btn, LV_EVENT_CLICKED, (void *)(uintptr_t)btn_bit);

    lv_obj_t *lbl = lv_label_create(btn);
    lv_label_set_text(lbl, text);
    lv_obj_center(lbl);
    lv_obj_set_style_text_font(lbl, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(lbl, COL_TEXT_MAIN, 0);
}
#endif

lv_obj_t *ui_screen_syslog_build(void)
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

#if CONFIG_GATEWAY_TOUCH_ENABLE
    create_syslog_btn(s_scr_syslog, 7,   72, "< Main", BTN_BIT_PAGE);
    create_syslog_btn(s_scr_syslog, 84,  72, "Up",     BTN_BIT_UP);
    create_syslog_btn(s_scr_syslog, 161, 72, "Down",   BTN_BIT_DOWN);
#else
    s_lbl_log_footer = lv_label_create(s_scr_syslog);
    lv_label_set_text(s_lbl_log_footer, "[P] Main [U/D] Scroll  Sleep:10s");
    lv_obj_align(s_lbl_log_footer, LV_ALIGN_BOTTOM_MID, 0, -5);
    lv_obj_set_style_text_font(s_lbl_log_footer, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(s_lbl_log_footer, lv_color_hex(0x64748B), 0);
#endif

    return s_scr_syslog;
}

void ui_screen_syslog_fetch_snapshot(uint32_t *syslog_offset, ui_syslog_snapshot_t *out)
{
    if (!syslog_offset || !out) {
        return;
    }

    uint32_t total = edge_syslog_count();
    if (total == 0) {
        *syslog_offset = 0;
    } else if (*syslog_offset >= total) {
        *syslog_offset = (total > SYSLOG_PAGE_ROWS) ? (total - SYSLOG_PAGE_ROWS) : 0;
    }

    out->total  = total;
    out->offset = *syslog_offset;
    out->count  = edge_syslog_read_reverse(*syslog_offset, out->recs, SYSLOG_PAGE_ROWS);
}

void ui_screen_syslog_render_locked(const ui_syslog_snapshot_t *snap)
{
    if (!snap) {
        return;
    }

    uint32_t total  = snap->total;
    uint32_t offset = snap->offset;
    size_t   count  = snap->count;
    const edge_syslog_record_t *recs = snap->recs;
    bool force = !s_syslog_cache.initialized;

    char buf[64];
    if (count > 0) {
        snprintf(buf, sizeof(buf), "#%lu-%lu / %lu",
                 (unsigned long)(offset + 1),
                 (unsigned long)(offset + count),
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

#if !CONFIG_GATEWAY_TOUCH_ENABLE
    int sleep_rem = ui_get_sleep_remain_sec();
    if (sleep_rem < 0) {
        snprintf(buf, sizeof(buf), "[P]Main [U/D]Scroll  Sleep:OFF");
    } else {
        snprintf(buf, sizeof(buf), "[P]Main [U/D]Scroll  Sleep:%ds", sleep_rem);
    }
    if (force || strcmp(buf, s_syslog_cache.footer_str) != 0) {
        lv_label_set_text(s_lbl_log_footer, buf);
        strncpy(s_syslog_cache.footer_str, buf, sizeof(s_syslog_cache.footer_str) - 1);
        s_syslog_cache.footer_str[sizeof(s_syslog_cache.footer_str) - 1] = '\0';
    }
#endif

    s_syslog_cache.initialized = true;
}
