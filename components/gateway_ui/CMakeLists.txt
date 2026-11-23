idf_component_register(
    SRCS "gateway_ui.c"
    INCLUDE_DIRS "include"
    REQUIRES driver esp_lcd esp_timer freertos edge_storage modbus_rtu net_mqtt espressif__esp_lcd_ili9341 espressif__esp_lvgl_port lvgl__lvgl
)
