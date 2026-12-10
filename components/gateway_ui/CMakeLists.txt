idf_component_register(
    SRCS "gateway_ui.c" "ui_bsp.c" "ui_touch_xpt2046.c" "ui_screen_main.c" "ui_screen_syslog.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "priv_include"
    REQUIRES driver esp_lcd esp_timer freertos edge_storage modbus_rtu espressif__esp_lcd_ili9341 espressif__esp_lvgl_port lvgl__lvgl
)
