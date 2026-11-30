idf_component_register(
    SRCS "app_main.c" "cmd_auth.c"
    INCLUDE_DIRS "."
    REQUIRES modbus_rtu edge_storage edge_ota net_mqtt gateway_ui driver esp_system freertos json mbedtls nvs_flash
)
