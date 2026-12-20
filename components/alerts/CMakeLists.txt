idf_component_register(
    SRCS "alerts.c" "alert_logic.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "."
    PRIV_REQUIRES fluid_logic sensors nvs_flash esp_http_client http_parser mbedtls json esp_netif esp_timer ota_update log freertos
)
