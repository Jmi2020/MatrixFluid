idf_component_register(SRCS "main.c"
                       PRIV_REQUIRES settings led_matrix sensors display_controller wifi_config ota_update alerts
                                     esp_system esp_timer log freertos)
