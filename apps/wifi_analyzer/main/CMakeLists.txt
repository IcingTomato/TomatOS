idf_component_register(
    SRCS "main.c"
    INCLUDE_DIRS "."
    REQUIRES m5paper_bsp esp_wifi esp_event esp_netif nvs_flash
)
