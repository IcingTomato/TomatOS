idf_component_register(
    SRCS "main.c" "disk_mode.c" "file_mgr.c" "web_files.c"
    INCLUDE_DIRS "."
    REQUIRES m5paper_bsp nvs_flash espressif__esp_tinyusb sdmmc driver esp_http_server json
)
