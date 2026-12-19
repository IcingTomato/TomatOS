idf_component_register(
    SRCS "main.c" "vt100.c" "ssh_client.c"
    INCLUDE_DIRS "."
    REQUIRES byok_bsp skuodi__libssh2_esp lwip nvs_flash json
)
