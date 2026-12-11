set(BLE_GW_SRCS
    "ble_prov_core.c"
    "ble_gateway.c"
)

if(CONFIG_GATEWAY_BLE_ENABLE)
    list(APPEND BLE_GW_SRCS "ble_gatt_svr.c")
endif()

idf_component_register(
    SRCS ${BLE_GW_SRCS}
    INCLUDE_DIRS "include"
    REQUIRES json freertos
    PRIV_REQUIRES bt esp_timer esp_system heap log
)
