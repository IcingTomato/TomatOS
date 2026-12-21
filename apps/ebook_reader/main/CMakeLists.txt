idf_component_register(
    SRCS "main.c" "cjk_font.c" "book_engine.c"
    INCLUDE_DIRS "."
    REQUIRES byok_bsp esp_rom nvs_flash json
)
