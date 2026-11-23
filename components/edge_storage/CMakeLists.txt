idf_component_register(
    SRCS "edge_storage.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_partition freertos esp_timer nvs_flash
)
