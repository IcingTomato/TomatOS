idf_component_register(
    SRCS "main.c" "rtc_pcf8563.c" "weather_net.c"
    INCLUDE_DIRS "."
    REQUIRES m5paper_bsp driver esp_http_client lwip nvs_flash json
)
