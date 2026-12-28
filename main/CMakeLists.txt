idf_component_register(
    SRCS "app_main.c" "cmd_auth.c" "cmd_handler.c" "telemetry_service.c" "ota_self_test.c" "prov_txn.c" "prov_worker.c"
    INCLUDE_DIRS "."
    REQUIRES modbus_rtu edge_storage edge_ota net_mqtt gateway_ui ble_gateway driver esp_system espcoredump freertos json mbedtls nvs_flash
)
