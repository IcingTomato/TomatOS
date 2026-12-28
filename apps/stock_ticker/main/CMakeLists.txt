idf_component_register(
    SRCS "main.c" "stock_net.c"
    INCLUDE_DIRS "."
    REQUIRES m5paper_bsp esp_http_client esp-tls mbedtls nvs_flash json
)
