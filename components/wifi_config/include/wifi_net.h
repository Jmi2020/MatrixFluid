/**
 * @file wifi_net.h
 * @brief The device's own Wi-Fi network (always on) plus an optional home Wi-Fi connection
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WIFI_NET_AP_SSID      "MatrixFluid-Config"
#define WIFI_NET_AP_IP        "192.168.4.1"
#define WIFI_NET_HOSTNAME     "matrixfluid"
#define WIFI_NET_SSID_MAX     32
#define WIFI_NET_PASSWORD_MAX 64

typedef struct {
    bool enabled;
    bool has_credentials;
    bool connecting;
    bool connected;
    char ssid[WIFI_NET_SSID_MAX + 1];
    char ip[16];
    int last_reason;
    char last_error[64];
} wifi_net_status_t;

typedef void (*wifi_net_ip_callback_t)(const char *ip);

/**
 * Start the device's own network, then try home Wi-Fi in the background. An error means the
 * device's own network is not running. Home Wi-Fi problems never cause an error here.
 * use_home false leaves home Wi-Fi off until the next start, whatever the saved settings say.
 */
esp_err_t wifi_net_start(wifi_net_ip_callback_t on_home_ip, bool use_home);

bool wifi_net_ap_running(void);
uint8_t wifi_net_ap_clients(void);
void wifi_net_get_status(wifi_net_status_t *out);

/**
 * Check and save home Wi-Fi settings, then apply them about a second later so that an HTTP
 * reply can still be sent. password NULL keeps the saved one. On failure nothing changes, and
 * *problem explains why.
 */
esp_err_t wifi_net_set_home(bool enabled, const char *ssid, const char *password, const char **problem);
esp_err_t wifi_net_forget_home(void);

/** Apply a changed access point password from settings, about a second later. */
void wifi_net_reload_ap(void);

#ifdef __cplusplus
}
#endif
