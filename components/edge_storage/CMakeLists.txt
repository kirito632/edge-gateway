idf_component_register(
    SRCS "edge_storage.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_partition esp_system freertos esp_timer nvs_flash app_update
)
