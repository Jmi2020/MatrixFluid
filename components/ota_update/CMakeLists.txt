idf_component_register(
    SRCS "ota_update.c" "ota_github.c" "version_cmp.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_http_server
    PRIV_INCLUDE_DIRS "."
    PRIV_REQUIRES esp_https_ota esp_http_client mbedtls app_update bootloader_support esp_app_format esp_partition esp_system esp_timer log freertos
)
