idf_component_register(
    SRCS "edge_ota.c"
    INCLUDE_DIRS "include"
    REQUIRES app_update esp_https_ota esp_http_client mbedtls esp_system freertos edge_storage
)
