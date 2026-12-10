idf_component_register(
    SRCS "edge_storage.c" "edge_config.c" "edge_syslog.c" "edge_cache_v3_codec.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "priv_include"
    REQUIRES esp_partition esp_system freertos esp_timer nvs_flash
)
