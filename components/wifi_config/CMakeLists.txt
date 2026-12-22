idf_component_register(
    SRCS "wifi_net.c" "portal_http.c" "portal_logs.c" "crash_info.c" "host_check.c" "json_depth.c" "boot_plan.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "."
    EMBED_TXTFILES "www/index.html"
    REQUIRES settings display_controller
    PRIV_REQUIRES esp_wifi esp_netif esp_event esp_http_server nvs_flash json lwip log freertos esp_timer
                  esp_system sensors alerts ota_update espcoredump esp_driver_usb_serial_jtag
)
