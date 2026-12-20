#include "wifi_net.h"

#include <stdio.h>
#include <string.h>
#include "esp_check.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mdns.h"
#include "nvs.h"
#include "ota_update.h"
#include "portal_logs.h"
#include "settings.h"

static const char *TAG = "wifi_net";

#define AP_CHANNEL             1
#define AP_MAX_CLIENTS         4
#define RETRY_FIRST_MS         5000
#define RETRY_MAX_MS           60000  // Also how soon a low-level alert can leave after coming home
#define RETRY_WITH_CLIENT_MS   60000  // Each attempt briefly takes the radio away from our own network
#define APPLY_DELAY_MS         1000   // Lets the HTTP reply leave first
#define APPLY_RETRY_MS         5000
#define NVS_NAMESPACE          "wifi_sta"
#define NVS_KEY                "config"

enum { EV_APPLY_HOME = 1, EV_APPLY_AP = 2, EV_LOST = 4, EV_GOT_IP = 8 };

typedef struct {
    bool enabled;
    char ssid[WIFI_NET_SSID_MAX + 1];
    char password[WIFI_NET_PASSWORD_MAX + 1];
} home_config_t;  // Stored as a blob by earlier firmware: do not change the layout

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static home_config_t s_home;         // Guarded by s_mux
static wifi_net_status_t s_status;   // Guarded by s_mux (connection fields only)
static TaskHandle_t s_task;
static esp_netif_t *s_ap_netif;
static esp_netif_t *s_sta_netif;
static volatile bool s_ap_running;
static wifi_net_ip_callback_t s_on_home_ip;

static home_config_t home_copy(void) {
    portENTER_CRITICAL(&s_mux);
    const home_config_t c = s_home;
    portEXIT_CRITICAL(&s_mux);
    return c;
}

static bool wants_home(const home_config_t *c) {
    return c->enabled && c->ssid[0];
}

static void set_connection(bool connecting, bool connected, const char *ip, int reason, const char *error) {
    portENTER_CRITICAL(&s_mux);
    s_status.connecting = connecting;
    s_status.connected = connected;
    strlcpy(s_status.ip, ip ? ip : "", sizeof(s_status.ip));
    s_status.last_reason = reason;
    strlcpy(s_status.last_error, error ? error : "", sizeof(s_status.last_error));
    portEXIT_CRITICAL(&s_mux);
}

static const char *reason_text(int reason) {
    switch (reason) {
        case WIFI_REASON_NO_AP_FOUND:            return "Network not found";
        case WIFI_REASON_AUTH_FAIL:
        case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
        case WIFI_REASON_HANDSHAKE_TIMEOUT:      return "Wrong password, or the signal is weak";
        case WIFI_REASON_BEACON_TIMEOUT:         return "Signal lost";
        case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
        case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD: return "The network's security type is not supported";
        default:                                 return "Connection failed";
    }
}

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data) {
    (void)arg;
    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *e = data;
        char ip[16];
        snprintf(ip, sizeof(ip), IPSTR, IP2STR(&e->ip_info.ip));
        set_connection(false, true, ip, 0, NULL);
        portal_logs_network_changed(true);
        xTaskNotify(s_task, EV_GOT_IP, eSetBits);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *e = data;
        portal_logs_network_changed(false);
        portENTER_CRITICAL(&s_mux);
        const bool in_use = s_status.connecting || s_status.connected;
        portEXIT_CRITICAL(&s_mux);
        if (e->reason == WIFI_REASON_ASSOC_LEAVE && !in_use) {
            return;  // We disconnected on purpose. Routers send the same reason, but then we were in use
        }
        set_connection(false, false, NULL, e->reason, reason_text(e->reason));
        xTaskNotify(s_task, EV_LOST, eSetBits);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_START) {
        s_ap_running = true;
        // Phones and computers also ask for an IPv6 address when they look up matrixfluid.local, and
        // wait 5 seconds if nothing answers. A local address gives them one.
        esp_netif_create_ip6_linklocal(s_ap_netif);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        esp_netif_create_ip6_linklocal(s_sta_netif);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STOP) {
        s_ap_running = false;
    }
}

static esp_err_t configure_ap(void) {
    settings_t settings;
    settings_get(&settings);
    wifi_config_t ap = {
        .ap = {
            .ssid = WIFI_NET_AP_SSID,
            .ssid_len = sizeof(WIFI_NET_AP_SSID) - 1,
            .channel = AP_CHANNEL,
            .max_connection = AP_MAX_CLIENTS,
            .authmode = WIFI_AUTH_WPA2_PSK,
        },
    };
    strlcpy((char *)ap.ap.password, settings.ap_password, sizeof(ap.ap.password));
    return esp_wifi_set_config(WIFI_IF_AP, &ap);
}

typedef enum { APPLY_DONE, APPLY_CONNECT, APPLY_RETRY } apply_result_t;

/** Switch home Wi-Fi on or off without restarting our own network. */
static apply_result_t apply_home(void) {
    const home_config_t home = home_copy();
    set_connection(false, false, NULL, 0, NULL);  // First, so on_event() knows the disconnect is ours
    esp_wifi_disconnect();

    if (!wants_home(&home)) {
        return esp_wifi_set_mode(WIFI_MODE_AP) == ESP_OK ? APPLY_DONE : APPLY_RETRY;
    }
    wifi_config_t sta = {0};
    memcpy(sta.sta.ssid, home.ssid, strnlen(home.ssid, sizeof(sta.sta.ssid)));
    memcpy(sta.sta.password, home.password, strnlen(home.password, sizeof(sta.sta.password)));
    sta.sta.threshold.authmode = home.password[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    sta.sta.pmf_cfg.capable = true;

    esp_err_t err = esp_wifi_set_mode(WIFI_MODE_APSTA);
    if (err == ESP_OK) {
        err = esp_wifi_set_config(WIFI_IF_STA, &sta);
    }
    if (err == ESP_OK) {
        return APPLY_CONNECT;
    }
    ESP_LOGE(TAG, "Home Wi-Fi settings not applied: %s", esp_err_to_name(err));
    if (err == ESP_ERR_WIFI_PASSWORD || err == ESP_ERR_WIFI_SSID || err == ESP_ERR_INVALID_ARG) {
        set_connection(false, false, NULL, 0, "These Wi-Fi settings were rejected");
        return APPLY_DONE;
    }
    return APPLY_RETRY;  // For example, the driver was still busy with the previous attempt
}

static int64_t now_ms(void) {
    return esp_timer_get_time() / 1000;
}

// The only task that connects or reconfigures Wi-Fi after start-up. It never sleeps anywhere but in
// xTaskNotifyWait(), and checks events against the current state, so none of them can get lost.
static void net_task(void *arg) {
    (void)arg;
    int64_t connect_at = 0;  // 0 = nothing scheduled
    int64_t apply_at = 0;
    uint32_t to_apply = 0;
    uint32_t retry_ms = RETRY_FIRST_MS;
    bool ip_reported = false;

    while (1) {
        TickType_t wait = portMAX_DELAY;
        const int64_t next = !apply_at ? connect_at : !connect_at || apply_at < connect_at ? apply_at : connect_at;
        if (next) {
            const int64_t left = next - now_ms();
            wait = left > 0 ? pdMS_TO_TICKS((uint32_t)left) + 1 : 0;
        }
        uint32_t events = 0;
        xTaskNotifyWait(0, UINT32_MAX, &events, wait);
        const int64_t now = now_ms();

        if (events & (EV_APPLY_HOME | EV_APPLY_AP)) {
            to_apply |= events & (EV_APPLY_HOME | EV_APPLY_AP);
            apply_at = now + APPLY_DELAY_MS;
        }
        if (apply_at && now >= apply_at && ota_update_busy()) {
            apply_at = now + APPLY_RETRY_MS;  // Reconfiguring Wi-Fi would cut the update off
        }
        if (apply_at && now >= apply_at) {
            if ((to_apply & EV_APPLY_AP) && configure_ap() == ESP_OK) {
                to_apply &= ~EV_APPLY_AP;
            }
            if (to_apply & EV_APPLY_HOME) {
                const apply_result_t result = apply_home();
                connect_at = result == APPLY_CONNECT ? now + 300 : 0;  // After the disconnect event has passed
                retry_ms = RETRY_FIRST_MS;
                if (result != APPLY_RETRY) {
                    to_apply &= ~EV_APPLY_HOME;
                }
            }
            apply_at = to_apply ? now + APPLY_RETRY_MS : 0;
            if (to_apply) {
                ESP_LOGW(TAG, "Wi-Fi settings not applied yet, trying again");
            }
        }

        wifi_net_status_t st;
        wifi_net_get_status(&st);
        if ((events & EV_GOT_IP) && st.connected) {
            ESP_LOGI(TAG, "Home Wi-Fi connected: http://%s/ or http://" WIFI_NET_HOSTNAME ".local/", st.ip);
            connect_at = 0;
            retry_ms = RETRY_FIRST_MS;
            if (!ip_reported && s_on_home_ip) {
                ip_reported = true;  // Once per start, not on every reconnect
                s_on_home_ip(st.ip);
            }
        }
        if ((events & EV_LOST) && !st.connected && !connect_at && !(to_apply & EV_APPLY_HOME) && st.enabled && st.has_credentials) {
            uint32_t delay = retry_ms;
            if (wifi_net_ap_clients() > 0 && delay < RETRY_WITH_CLIENT_MS) {
                delay = RETRY_WITH_CLIENT_MS;
            }
            connect_at = now + delay;
            retry_ms = retry_ms * 2 < RETRY_MAX_MS ? retry_ms * 2 : RETRY_MAX_MS;
            ESP_LOGW(TAG, "Home Wi-Fi unavailable, next attempt in %lu s", (unsigned long)(delay / 1000));
        }

        if (connect_at && now >= connect_at) {
            if (ota_update_busy()) {
                connect_at = now + RETRY_FIRST_MS;  // Never disturb an upload
                continue;
            }
            connect_at = 0;
            portENTER_CRITICAL(&s_mux);
            s_status.connecting = !s_status.connected;
            portEXIT_CRITICAL(&s_mux);
            const esp_err_t err = esp_wifi_connect();
            if (err != ESP_OK && !st.connected) {
                ESP_LOGW(TAG, "Connect failed: %s", esp_err_to_name(err));
                set_connection(false, false, NULL, 0, "Connection failed");
                connect_at = now + retry_ms;
            }
        }
    }
}

static void load_home(void) {
    home_config_t saved;
    size_t len = sizeof(saved);
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    if (nvs_get_blob(h, NVS_KEY, &saved, &len) == ESP_OK && len == sizeof(saved)) {
        saved.ssid[sizeof(saved.ssid) - 1] = '\0';
        saved.password[sizeof(saved.password) - 1] = '\0';
        portENTER_CRITICAL(&s_mux);
        s_home = saved;
        portEXIT_CRITICAL(&s_mux);
    }
    nvs_close(h);
}

static esp_err_t save_home(const home_config_t *c) {
    nvs_handle_t h;
    ESP_RETURN_ON_ERROR(nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h), TAG, "NVS open failed");
    esp_err_t err = nvs_set_blob(h, NVS_KEY, c, sizeof(*c));
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

/** Earlier firmware let the Wi-Fi driver keep a second copy of the password. Remove it. */
static void erase_driver_copy(void) {
    nvs_handle_t h;
    if (nvs_open("nvs.net80211", NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_all(h);
        nvs_commit(h);
        nvs_close(h);
    }
}

static void start_mdns(void) {
    if (mdns_init() != ESP_OK || mdns_hostname_set(WIFI_NET_HOSTNAME) != ESP_OK) {
        ESP_LOGW(TAG, "mDNS not started. Use the IP address instead");
        return;
    }
    mdns_instance_name_set("MatrixFluid");
    mdns_service_add(NULL, "_http", "_tcp", 80, NULL, 0);
}

esp_err_t wifi_net_start(wifi_net_ip_callback_t on_home_ip, bool use_home) {
    if (s_task) {
        return ESP_OK;
    }
    s_on_home_ip = on_home_ip;
    load_home();
    erase_driver_copy();

    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "netif init failed");
    ESP_RETURN_ON_ERROR(esp_event_loop_create_default(), TAG, "event loop failed");
    s_ap_netif = esp_netif_create_default_wifi_ap();
    s_sta_netif = esp_netif_create_default_wifi_sta();
    if (!s_ap_netif || !s_sta_netif) {
        return ESP_ERR_NO_MEM;
    }
    esp_netif_set_hostname(s_sta_netif, WIFI_NET_HOSTNAME);

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    cfg.nvs_enable = 0;  // We store the settings ourselves
    ESP_RETURN_ON_ERROR(esp_wifi_init(&cfg), TAG, "Wi-Fi init failed");

    // Needs to exist before events arrive.
    if (xTaskCreate(net_task, "wifi_net", 4096, NULL, 4, &s_task) != pdPASS) {
        s_task = NULL;
        return ESP_ERR_NO_MEM;
    }
    ESP_RETURN_ON_ERROR(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL), TAG, "handler");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, NULL), TAG, "handler");

    // Our own network first and on its own, so bad home Wi-Fi settings can never prevent it.
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_AP), TAG, "AP mode failed");
    ESP_RETURN_ON_ERROR(configure_ap(), TAG, "AP config failed");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "Wi-Fi start failed");
    start_mdns();

    const home_config_t home = home_copy();
    if (use_home && wants_home(&home)) {
        xTaskNotify(s_task, EV_APPLY_HOME, eSetBits);
    }
    ESP_LOGI(TAG, "Own network \"%s\" started: http://" WIFI_NET_AP_IP "/", WIFI_NET_AP_SSID);
    return ESP_OK;
}

bool wifi_net_ap_running(void) {
    return s_ap_running;
}

uint8_t wifi_net_ap_clients(void) {
    wifi_sta_list_t list;
    return esp_wifi_ap_get_sta_list(&list) == ESP_OK ? (uint8_t)list.num : 0;
}

void wifi_net_get_status(wifi_net_status_t *out) {
    portENTER_CRITICAL(&s_mux);
    *out = s_status;
    out->enabled = s_home.enabled;
    out->has_credentials = s_home.ssid[0] != '\0';
    memcpy(out->ssid, s_home.ssid, sizeof(out->ssid));
    portEXIT_CRITICAL(&s_mux);
}

static esp_err_t commit_home(const home_config_t *next) {
    const esp_err_t err = save_home(next);
    if (err != ESP_OK) {
        return err;
    }
    portENTER_CRITICAL(&s_mux);
    s_home = *next;
    portEXIT_CRITICAL(&s_mux);
    if (s_task) {
        xTaskNotify(s_task, EV_APPLY_HOME, eSetBits);
    }
    return ESP_OK;
}

esp_err_t wifi_net_set_home(bool enabled, const char *ssid, const char *password, const char **problem) {
    home_config_t next = home_copy();
    *problem = NULL;

    if (ssid && strcmp(ssid, next.ssid) != 0) {
        if (ssid[0] && !password) {
            *problem = "Enter the password for this network, or tick \"This network has no password\"";
            return ESP_ERR_INVALID_ARG;
        }
        if (strlen(ssid) > WIFI_NET_SSID_MAX) {
            *problem = "The network name is too long";
            return ESP_ERR_INVALID_ARG;
        }
        memset(next.ssid, 0, sizeof(next.ssid));
        strlcpy(next.ssid, ssid, sizeof(next.ssid));
        memset(next.password, 0, sizeof(next.password));  // The old password belongs to the old network
    }
    if (password) {
        const size_t len = strlen(password);
        if (len != 0 && (len < 8 || len > WIFI_NET_PASSWORD_MAX)) {
            *problem = "The password must have 8 to 64 characters, or be empty for an open network";
            return ESP_ERR_INVALID_ARG;
        }
        memset(next.password, 0, sizeof(next.password));
        strlcpy(next.password, password, sizeof(next.password));
    }
    next.enabled = enabled;
    if (enabled && !next.ssid[0]) {
        *problem = "Enter a network name first";
        return ESP_ERR_INVALID_ARG;
    }

    const esp_err_t err = commit_home(&next);
    if (err != ESP_OK) {
        *problem = "The settings could not be saved to flash";
    }
    return err;
}

esp_err_t wifi_net_forget_home(void) {
    const home_config_t empty = {0};
    return commit_home(&empty);
}

void wifi_net_reload_ap(void) {
    if (s_task) {
        xTaskNotify(s_task, EV_APPLY_AP, eSetBits);
    }
}
