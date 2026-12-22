#include "alerts.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include "alert_logic.h"
#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_netif_sntp.h"
#include "esp_timer.h"
#include "fluid_sensors.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "http_parser.h"
#include "nvs.h"
#include "ota_update.h"

static const char *TAG = "alerts";

#define NAMESPACE        "alerts"
#define TASK_STACK_BYTES 8192   // TLS handshakes need most of this
#define CHECK_INTERVAL_S 5
#define CLOCK_VALID      1700000000

typedef struct {
    bool enabled;
    char url[ALERTS_URL_MAX + 1];
    char auth[ALERTS_AUTH_MAX + 1];
} config_t;

static SemaphoreHandle_t s_lock;
static config_t s_config;           // Guarded by s_lock
static alerts_status_t s_status;    // Guarded by s_lock (sending, last_sent, last_result)
static bool s_new_receiver;         // Guarded by s_lock. The address changed: forget what was already sent
static bool s_retry_now;            // Guarded by s_lock. Settings were saved: do not wait out an old failure
static TaskHandle_t s_task;
static bool (*s_is_online)(void);

static int64_t clock_now(void) {
    const time_t t = time(NULL);
    return t > CLOCK_VALID ? (int64_t)t : 0;
}

/** The HTTP client logs addresses it cannot parse in full, and they contain secrets: refuse them here. */
static bool valid_url(const char *url) {
    if (strncasecmp(url, "https://", 8) != 0 && strncasecmp(url, "http://", 7) != 0) {
        return false;
    }
    struct http_parser_url parts;
    http_parser_url_init(&parts);
    return http_parser_parse_url(url, strlen(url), 0, &parts) == 0 && (parts.field_set & (1 << UF_HOST));
}

static void load(alert_saved_t *saved) {
    nvs_handle_t h;
    if (nvs_open(NAMESPACE, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    if (nvs_erase_key(h, "config") == ESP_OK) {
        nvs_commit(h);  // Schedule settings from earlier firmware, which never worked
    }
    uint8_t b = 0;
    size_t len = sizeof(s_config.url);
    if (nvs_get_str(h, "url", s_config.url, &len) != ESP_OK) s_config.url[0] = '\0';
    len = sizeof(s_config.auth);
    if (nvs_get_str(h, "auth", s_config.auth, &len) != ESP_OK) s_config.auth[0] = '\0';
    s_config.enabled = nvs_get_u8(h, "enabled", &b) == ESP_OK && b && valid_url(s_config.url);
    saved->sent = nvs_get_u8(h, "sent", &b) == ESP_OK && b;
    if (nvs_get_i64(h, "sent_at", &saved->sent_epoch) != ESP_OK) saved->sent_epoch = 0;
    nvs_close(h);
}

static void store_saved(const alert_saved_t *saved) {
    nvs_handle_t h;
    esp_err_t err = nvs_open(NAMESPACE, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_u8(h, "sent", saved->sent);
        if (err == ESP_OK) err = nvs_set_i64(h, "sent_at", saved->sent_epoch);
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Alert state not saved: %s", esp_err_to_name(err));
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_status.last_sent = saved->sent ? saved->sent_epoch : 0;
    xSemaphoreGive(s_lock);
}

static void set_result(bool sending, const char *result) {
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_status.sending = sending;
    if (result) {
        strlcpy(s_status.last_result, result, sizeof(s_status.last_result));
    }
    xSemaphoreGive(s_lock);
}

static bool deliver(bool test, fluid_level_t level) {
    static config_t cfg;  // Alert task only. Too large for the stack next to TLS
    xSemaphoreTake(s_lock, portMAX_DELAY);
    cfg = s_config;
    xSemaphoreGive(s_lock);
    set_result(true, NULL);

    const char *message = test ? "MatrixFluid test: alerts are working."
                               : "MatrixFluid: the tank is low. Refill it soon.";
    cJSON *json = cJSON_CreateObject();
    cJSON_AddStringToObject(json, "text", message);     // Slack
    cJSON_AddStringToObject(json, "content", message);  // Discord
    cJSON_AddStringToObject(json, "event", test ? "test" : "low");
    cJSON_AddStringToObject(json, "level", fluid_level_to_string(level));
    char *body = cJSON_PrintUnformatted(json);
    cJSON_Delete(json);

    esp_err_t err = ESP_ERR_NO_MEM;
    int code = 0;
    const esp_http_client_config_t http = {
        .url = cfg.url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 10000,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .disable_auto_redirect = true,  // The authorization value must not follow to another host
        .buffer_size = 2048,
        .buffer_size_tx = 1024,
    };
    esp_http_client_handle_t client = body ? esp_http_client_init(&http) : NULL;
    if (client) {
        esp_http_client_set_header(client, "Content-Type", "application/json");
        if (cfg.auth[0]) {
            esp_http_client_set_header(client, "Authorization", cfg.auth);
        }
        esp_http_client_set_post_field(client, body, (int)strlen(body));
        err = esp_http_client_perform(client);
        code = esp_http_client_get_status_code(client);
        esp_http_client_cleanup(client);
    }
    cJSON_free(body);

    const bool ok = err == ESP_OK && code >= 200 && code < 300;
    char result[sizeof(s_status.last_result)];
    if (ok) {
        snprintf(result, sizeof(result), "%s delivered", test ? "Test" : "Low-level alert");
    } else if (err == ESP_OK) {
        snprintf(result, sizeof(result), "The receiver refused it (HTTP %d)", code);
    } else {
        snprintf(result, sizeof(result), "Could not reach the receiver (%s)", esp_err_to_name(err));
    }
    set_result(false, result);
    ESP_LOGI(TAG, "%s", result);
    return ok;
}

static void alert_task(void *arg) {
    alert_state_t state = {.saved = *(alert_saved_t *)arg};
    bool clock_started = false;
    uint32_t online_since = 0;

    while (1) {
        const bool test = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(CHECK_INTERVAL_S * 1000)) > 0;
        const uint32_t up = (uint32_t)(esp_timer_get_time() / 1000000);
        const bool online = s_is_online();
        if (!online) {
            online_since = 0;
        } else if (online_since == 0) {
            online_since = up ? up : 1;
        }
        if (online && !clock_started) {
            const esp_sntp_config_t sntp = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
            clock_started = esp_netif_sntp_init(&sntp) == ESP_OK;
        }

        const alert_input_t in = {
            .level = fluid_sensors_get_level(),
            .uptime_s = up,
            .epoch = clock_now(),
            .online = online,
            .online_for_s = online ? up - online_since : 0,
        };
        if (test) {
            if (online) {
                deliver(true, in.level);
            } else {
                set_result(false, "Not sent: home Wi-Fi is not connected");
            }
            continue;
        }

        xSemaphoreTake(s_lock, portMAX_DELAY);
        const bool enabled = s_config.enabled;
        const bool new_receiver = s_new_receiver;
        s_new_receiver = false;
        if (s_retry_now) {
            s_retry_now = false;
            state.failures = 0;
            state.retry_at_s = 0;
        }
        xSemaphoreGive(s_lock);
        if (new_receiver) {
            state = (alert_state_t){0};
            store_saved(&state.saved);
        }
        if (!enabled || up < 10 || ota_update_busy()) {
            continue;
        }
        switch (alert_logic_step(&state, &in)) {
            case ALERT_SEND:
                if (alert_logic_result(&state, &in, deliver(false, in.level))) {
                    store_saved(&state.saved);
                }
                break;
            case ALERT_SAVE:
                store_saved(&state.saved);
                break;
            case ALERT_NOTHING:
                break;
        }
    }
}

esp_err_t alerts_init(bool (*is_online)(void)) {
    if (s_task) {
        return ESP_OK;
    }
    if (!is_online) {
        return ESP_ERR_INVALID_ARG;
    }
    s_is_online = is_online;
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) {
        return ESP_ERR_NO_MEM;
    }
    static alert_saved_t saved;  // Read by the task when it starts
    load(&saved);
    s_status.last_sent = saved.sent ? saved.sent_epoch : 0;
    if (xTaskCreate(alert_task, "alerts", TASK_STACK_BYTES, &saved, 3, &s_task) != pdPASS) {
        s_task = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void alerts_get_status(alerts_status_t *out) {
    memset(out, 0, sizeof(*out));
    if (!s_task) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_status;
    out->enabled = s_config.enabled;
    out->has_url = s_config.url[0] != '\0';
    out->has_auth = s_config.auth[0] != '\0';
    const char *host = strstr(s_config.url, "://");
    if (host) {
        host += 3;
        size_t len = strcspn(host, "/?#");
        for (size_t i = len; i > 0; --i) {
            if (host[i - 1] == '@') {  // Never show credentials embedded in the address
                host += i;
                len -= i;
                break;
            }
        }
        if (len >= sizeof(out->host)) {
            len = sizeof(out->host) - 1;
        }
        memcpy(out->host, host, len);
        out->host[len] = '\0';
    }
    xSemaphoreGive(s_lock);
}

esp_err_t alerts_configure(bool enabled, const char *url, const char *auth, const char **problem) {
    *problem = "Alerts are not running";
    if (!s_task) {
        return ESP_ERR_INVALID_STATE;
    }
    if (url && url[0] && (strlen(url) > ALERTS_URL_MAX || !valid_url(url))) {
        *problem = "Enter a webhook address that starts with https:// or http:// (up to 255 characters)";
        return ESP_ERR_INVALID_ARG;
    }
    if (auth && (strlen(auth) > ALERTS_AUTH_MAX || strpbrk(auth, "\r\n"))) {
        *problem = "The authorization value is not valid";
        return ESP_ERR_INVALID_ARG;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = ESP_OK;
    const char *new_url = url ? url : s_config.url;
    const bool new_receiver = strcmp(new_url, s_config.url) != 0;
    // The saved authorization value belongs to the old address: never send it anywhere else.
    const char *new_auth = auth ? auth : new_receiver ? "" : s_config.auth;
    if (enabled && !new_url[0]) {
        *problem = "Enter a webhook address first";
        err = ESP_ERR_INVALID_ARG;
    } else {
        *problem = "The settings could not be saved to flash";
        nvs_handle_t h;
        err = nvs_open(NAMESPACE, NVS_READWRITE, &h);
        if (err == ESP_OK) {
            if (new_receiver) {
                err = nvs_erase_key(h, "auth");  // First, in case the power fails before the rest is written
                err = err == ESP_ERR_NVS_NOT_FOUND ? ESP_OK : err;
                if (err == ESP_OK) err = nvs_commit(h);
            }
            if (err == ESP_OK) err = nvs_set_u8(h, "enabled", enabled);
            if (err == ESP_OK) err = nvs_set_str(h, "url", new_url);
            if (err == ESP_OK) err = nvs_set_str(h, "auth", new_auth);
            if (err == ESP_OK) err = nvs_commit(h);
            nvs_close(h);
        }
        if (err == ESP_OK) {
            s_config.enabled = enabled;
            if (new_auth != s_config.auth) {
                strlcpy(s_config.auth, new_auth, sizeof(s_config.auth));
            }
            if (new_receiver) {
                strlcpy(s_config.url, new_url, sizeof(s_config.url));
                s_new_receiver = true;
            }
            s_retry_now = true;
            *problem = NULL;
        }
    }
    xSemaphoreGive(s_lock);
    return err;
}

esp_err_t alerts_send_test(void) {
    if (!s_task) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const bool ready = s_config.url[0] != '\0';
    if (ready) {
        s_status.sending = true;
        s_status.last_result[0] = '\0';
    }
    xSemaphoreGive(s_lock);
    if (!ready) {
        return ESP_ERR_INVALID_ARG;
    }
    xTaskNotifyGive(s_task);
    return ESP_OK;
}
