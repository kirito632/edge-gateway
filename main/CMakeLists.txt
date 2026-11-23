idf_component_register(
    SRCS "app_main.c"
    INCLUDE_DIRS "."
    REQUIRES modbus_rtu edge_storage net_mqtt gateway_ui driver esp_system freertos json
)
