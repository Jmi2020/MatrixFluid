#include "portal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "alerts.h"
#include "cJSON.h"
#include "crash_info.h"
#include "driver/usb_serial_jtag.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "fluid_sensors.h"
#include "host_check.h"
#include "json_depth.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "ota_github.h"
#include "ota_update.h"
#include "portal_logs.h"
#include "wifi_net.h"

static const char *TAG = "portal";

#define MAX_BODY_BYTES 1024
#define MAX_JSON_DEPTH 4     // The page sends flat objects. Each level costs cJSON about 64 bytes of stack
#define MAX_TASKS      32
#define MAX_DISCARD    (2 * 1024 * 1024)

extern const char index_html_start[] asm("_binary_index_html_start");

static httpd_handle_t s_server;
static volatile uint32_t s_last_beat_ms;

static uint32_t now_ms(void) {
    return (uint32_t)(esp_timer_get_time() / 1000);
}

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

// Handlers return ESP_OK even after an error reply: the server then reads the rest of the request.
// ESP_FAIL would close the connection with data unread, which resets it and loses our message.
static esp_err_t reply_error(httpd_req_t *req, const char *status, const char *message) {
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_sendstr(req, message);
    return req->content_len > MAX_DISCARD ? ESP_FAIL : ESP_OK;
}

static esp_err_t reply_ok(httpd_req_t *req) {
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static esp_err_t reply_json(httpd_req_t *req, cJSON *json) {
    char *text = json ? cJSON_PrintUnformatted(json) : NULL;
    cJSON_Delete(json);
    if (!text) {
        return reply_error(req, "503 Service Unavailable", "Not enough memory");
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const esp_err_t err = httpd_resp_sendstr(req, text);
    cJSON_free(text);
    return err;
}

/** Refuses requests made under another site's name. See host_check.h. */
static bool addressed_to_us(httpd_req_t *req) {
    char host[64];
    if (httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) == ESP_OK && host_is_ours(host)) {
        return true;
    }
    reply_error(req, "403 Forbidden", "Open the portal by its own address, for example http://" WIFI_NET_HOSTNAME ".local/");
    return false;
}

/**
 * Required for every change. Another website cannot add this header to a request to us without our
 * permission, which we never give, and cannot pretend to be us because the Host name is checked.
 */
static bool from_portal(httpd_req_t *req) {
    if (!addressed_to_us(req)) {
        return false;
    }
    if (httpd_req_get_hdr_value_len(req, "X-MatrixFluid") > 0) {
        return true;
    }
    reply_error(req, "403 Forbidden", "Missing X-MatrixFluid header");
    return false;
}

/** Read and parse the whole body. On failure the reply has been sent and NULL is returned. */
static cJSON *read_json(httpd_req_t *req) {
    if (!from_portal(req)) {
        return NULL;
    }
    if (req->content_len == 0 || req->content_len > MAX_BODY_BYTES) {
        reply_error(req, req->content_len ? "413 Content Too Large" : "400 Bad Request", "Request body missing or too large");
        return NULL;
    }
    char *body = malloc(req->content_len + 1);
    if (!body) {
        reply_error(req, "503 Service Unavailable", "Not enough memory");
        return NULL;
    }
    size_t got = 0;
    int stalls = 0;
    while (got < req->content_len) {
        const int n = httpd_req_recv(req, body + got, req->content_len - got);
        if (n > 0) {
            got += (size_t)n;
        } else if (n != HTTPD_SOCK_ERR_TIMEOUT || ++stalls >= 2) {
            free(body);
            reply_error(req, "408 Request Timeout", "The request did not arrive completely");
            return NULL;
        }
    }
    body[got] = '\0';
    if (!json_depth_within(body, got, MAX_JSON_DEPTH)) {
        free(body);
        reply_error(req, "400 Bad Request", "Invalid JSON: nested too deeply");
        return NULL;
    }
    cJSON *json = cJSON_Parse(body);
    free(body);
    if (!cJSON_IsObject(json)) {
        cJSON_Delete(json);
        reply_error(req, "400 Bad Request", "Invalid JSON");
        return NULL;
    }
    return json;
}

static void get_bool(const cJSON *json, const char *key, bool *out) {
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(json, key);
    if (cJSON_IsBool(item)) {
        *out = cJSON_IsTrue(item);
    }
}

static void get_uint(const cJSON *json, const char *key, uint32_t *out) {
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(json, key);
    if (cJSON_IsNumber(item)) {
        *out = item->valuedouble <= 0 ? 0 : item->valuedouble >= 1e6 ? 1000000 : (uint32_t)item->valuedouble;
    }
}

static const char *get_string(const cJSON *json, const char *key) {
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(json, key);
    return cJSON_IsString(item) ? item->valuestring : NULL;
}

display_controller_config_t portal_display_config(const settings_t *s) {
    return (display_controller_config_t){
        .mode = s->periodic_enabled ? DISPLAY_MODE_PERIODIC : DISPLAY_MODE_MANUAL_ONLY,
        .periodic_interval_ms = s->interval_s * 1000,
        .display_duration_ms = s->duration_s * 1000,
        .brightness = s->brightness,
    };
}

// ---------------------------------------------------------------------------
// Read-only endpoints
// ---------------------------------------------------------------------------

/** A list of start-up step names, such as ["LEDs", "log"]. */
static void add_steps(cJSON *parent, const char *key, uint32_t steps) {
    cJSON *list = cJSON_AddArrayToObject(parent, key);
    for (uint32_t step = 1; list && step <= BOOT_STEPS_ALL; step <<= 1) {
        if (steps & step & BOOT_STEPS_ALL) {
            cJSON_AddItemToArray(list, cJSON_CreateString(boot_step_name((boot_step_t)step)));
        }
    }
}

static void add_sensor(cJSON *list, const char *name, int gpio, int idx, bool wet) {
    if (!(FLUID_SENSORS_INSTALLED & FLUID_BIT(idx))) {
        return;
    }
    cJSON *s = cJSON_CreateObject();
    cJSON_AddStringToObject(s, "name", name);
    cJSON_AddNumberToObject(s, "gpio", gpio);
    cJSON_AddBoolToObject(s, "wet", wet);
    cJSON_AddItemToArray(list, s);
}

static esp_err_t on_status(httpd_req_t *req) {
    if (!addressed_to_us(req)) {
        return ESP_OK;
    }
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "level", fluid_level_to_string(fluid_sensors_get_level()));
    cJSON_AddNumberToObject(root, "uptime_s", (double)(esp_timer_get_time() / 1000000));
    cJSON_AddNumberToObject(root, "sensor_errors", fluid_sensors_get_error_count());
    cJSON_AddBoolToObject(root, "usb_host", usb_serial_jtag_is_connected());

    fluid_reading_t raw;
    fluid_sensors_read_raw(&raw);
    cJSON *sensors = cJSON_AddArrayToObject(root, "sensors");
    add_sensor(sensors, "Full", FLUID_FULL_SENSOR_GPIO, FLUID_IDX_FULL, raw.full_sensor_submerged);
    add_sensor(sensors, "Half", FLUID_HALF_SENSOR_GPIO, FLUID_IDX_HALF, raw.half_sensor_submerged);
    add_sensor(sensors, "Low", FLUID_LOW_SENSOR_GPIO, FLUID_IDX_LOW, raw.low_sensor_submerged);
    add_sensor(sensors, "Reserve", FLUID_EMPTY_SENSOR_GPIO, FLUID_IDX_RESERVE, raw.empty_sensor_submerged);

    display_stats_t stats = {0};
    display_controller_get_stats(&stats);
    cJSON *display = cJSON_AddObjectToObject(root, "display");
    cJSON_AddBoolToObject(display, "working", led_matrix_is_ready() && display_controller_is_healthy());
    cJSON_AddBoolToObject(display, "active", display_controller_is_active());
    cJSON_AddNumberToObject(display, "next_s", display_controller_seconds_to_next());
    cJSON_AddNumberToObject(display, "total", stats.total_displays);
    cJSON_AddStringToObject(display, "last_trigger", display_controller_trigger_to_string(stats.last_trigger));

    settings_t s;
    settings_get(&s);
    cJSON *config = cJSON_AddObjectToObject(root, "config");
    cJSON_AddBoolToObject(config, "periodic_enabled", s.periodic_enabled);
    cJSON_AddNumberToObject(config, "interval_s", s.interval_s);
    cJSON_AddNumberToObject(config, "duration_s", s.duration_s);
    cJSON_AddNumberToObject(config, "brightness", s.brightness);
    cJSON_AddBoolToObject(config, "demo_enabled", s.demo_enabled);

    wifi_net_status_t home;
    wifi_net_get_status(&home);
    cJSON *wifi = cJSON_AddObjectToObject(root, "wifi");
    cJSON_AddStringToObject(wifi, "ap_ssid", WIFI_NET_AP_SSID);
    cJSON_AddNumberToObject(wifi, "ap_clients", wifi_net_ap_clients());
    cJSON_AddBoolToObject(wifi, "ap_password_is_default", strcmp(s.ap_password, SETTINGS_AP_PASSWORD_DEFAULT) == 0);
    cJSON_AddBoolToObject(wifi, "enabled", home.enabled);
    cJSON_AddBoolToObject(wifi, "has_credentials", home.has_credentials);
    cJSON_AddBoolToObject(wifi, "connecting", home.connecting);
    cJSON_AddBoolToObject(wifi, "connected", home.connected);
    cJSON_AddStringToObject(wifi, "ssid", home.ssid);
    cJSON_AddStringToObject(wifi, "ip", home.ip);
    cJSON_AddStringToObject(wifi, "last_error", home.last_error);

    const crash_info_t *crash = crash_info_get();
    cJSON *restart = cJSON_AddObjectToObject(root, "restart");
    cJSON_AddStringToObject(restart, "reason", crash->restart_reason);
    cJSON_AddBoolToObject(restart, "unexpected", crash->unexpected);
    cJSON_AddBoolToObject(restart, "has_crash", crash->has_crash);
    cJSON_AddBoolToObject(restart, "record_unreadable", crash_info_record_unreadable());
    const boot_mode_t mode = crash_info_mode();
    cJSON_AddBoolToObject(restart, "safe_mode", mode != BOOT_NORMAL);
    cJSON_AddBoolToObject(restart, "last_resort", mode == BOOT_LAST_RESORT);
    add_steps(restart, "left_out", crash_info_left_out());
    add_steps(restart, "crashed_while_starting", crash_info_crashed_steps());
    cJSON_AddStringToObject(restart, "crash_task", crash->crash_task);
    cJSON_AddStringToObject(restart, "crash_reason", crash->crash_reason);

    ota_status_t ota;
    ota_update_get_status(&ota);
    cJSON *fw = cJSON_AddObjectToObject(root, "firmware");
    cJSON_AddStringToObject(fw, "version", ota.version);
    cJSON_AddStringToObject(fw, "built", ota.built);
    cJSON_AddStringToObject(fw, "slot", ota.slot);
    cJSON_AddBoolToObject(fw, "confirming", ota.confirming);
    cJSON_AddBoolToObject(fw, "busy", ota.busy);
    cJSON_AddStringToObject(fw, "rolled_back", ota.rolled_back);
    cJSON_AddStringToObject(fw, "last_error", ota.last_error);

    ota_github_status_t gh;
    ota_github_get_status(&gh);
    cJSON *github = cJSON_AddObjectToObject(root, "github");
    cJSON_AddStringToObject(github, "state", ota_github_state_name(gh.state));
    cJSON_AddStringToObject(github, "release", gh.release);
    cJSON_AddNumberToObject(github, "percent", gh.percent);
    cJSON_AddStringToObject(github, "error", gh.error);

    // The webhook address and authorization value are secrets and are never sent back.
    alerts_status_t al;
    alerts_get_status(&al);
    cJSON *alerts = cJSON_AddObjectToObject(root, "alerts");
    cJSON_AddBoolToObject(alerts, "enabled", al.enabled);
    cJSON_AddBoolToObject(alerts, "has_url", al.has_url);
    cJSON_AddBoolToObject(alerts, "has_auth", al.has_auth);
    cJSON_AddBoolToObject(alerts, "sending", al.sending);
    cJSON_AddStringToObject(alerts, "host", al.host);
    cJSON_AddNumberToObject(alerts, "last_sent", (double)al.last_sent);
    cJSON_AddStringToObject(alerts, "last_result", al.last_result);

    log_stream_status_t stream;
    portal_logs_get_stream(&stream);
    cJSON *log = cJSON_AddObjectToObject(root, "log_stream");
    cJSON_AddBoolToObject(log, "enabled", stream.enabled);
    cJSON_AddBoolToObject(log, "active", stream.active);
    cJSON_AddStringToObject(log, "host", stream.host);
    cJSON_AddNumberToObject(log, "port", stream.port);
    cJSON_AddNumberToObject(log, "dropped", stream.dropped);

    return reply_json(req, root);
}

static esp_err_t on_health(httpd_req_t *req) {
    if (!addressed_to_us(req)) {
        return ESP_OK;
    }
    cJSON *root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "uptime_s", (double)(esp_timer_get_time() / 1000000));
    cJSON_AddNumberToObject(root, "free_heap", esp_get_free_heap_size());
    cJSON_AddNumberToObject(root, "min_free_heap", esp_get_minimum_free_heap_size());
    cJSON_AddStringToObject(root, "idf", esp_get_idf_version());
    cJSON_AddBoolToObject(root, "display_ok", display_controller_is_healthy());
    cJSON_AddBoolToObject(root, "sensors_ok", fluid_sensors_is_healthy());

    // Smallest amount of stack each task has ever had left, in bytes.
    TaskStatus_t *tasks = calloc(MAX_TASKS, sizeof(*tasks));
    if (tasks) {
        const UBaseType_t n = uxTaskGetSystemState(tasks, MAX_TASKS, NULL);
        cJSON *stacks = cJSON_AddObjectToObject(root, "stack_free_min");
        for (UBaseType_t i = 0; i < n; ++i) {
            cJSON_AddNumberToObject(stacks, tasks[i].pcTaskName, tasks[i].usStackHighWaterMark);
        }
        free(tasks);
    }
    return reply_json(req, root);
}

static esp_err_t on_logs(httpd_req_t *req) {
    if (!addressed_to_us(req)) {
        return ESP_OK;
    }
    char *text = malloc(PORTAL_LOG_BYTES + 1);
    if (!text) {
        return reply_error(req, "503 Service Unavailable", "Not enough memory");
    }
    const size_t len = portal_logs_copy(text, PORTAL_LOG_BYTES + 1);
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const esp_err_t err = httpd_resp_send(req, text, (ssize_t)len);
    free(text);
    return err;
}

static esp_err_t on_index(httpd_req_t *req) {
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    return httpd_resp_sendstr(req, index_html_start);
}

// ---------------------------------------------------------------------------
// Changes
// ---------------------------------------------------------------------------

static esp_err_t save_and_apply(httpd_req_t *req, const settings_t *next) {
    if (settings_save(next) != ESP_OK) {
        return reply_error(req, "500 Internal Server Error", "The settings could not be saved to flash");
    }
    settings_t saved;
    settings_get(&saved);
    const display_controller_config_t cfg = portal_display_config(&saved);
    if (display_controller_set_config(&cfg) != ESP_OK || display_controller_set_demo(saved.demo_enabled) != ESP_OK) {
        return reply_error(req, "500 Internal Server Error", "Saved, but the display is not responding");
    }
    return reply_ok(req);
}

static esp_err_t on_config(httpd_req_t *req) {
    cJSON *json = read_json(req);
    if (!json) {
        return ESP_OK;
    }
    settings_t s;
    settings_get(&s);
    uint32_t brightness = s.brightness;
    get_bool(json, "periodic_enabled", &s.periodic_enabled);
    get_uint(json, "interval_s", &s.interval_s);
    get_uint(json, "duration_s", &s.duration_s);
    get_uint(json, "brightness", &brightness);
    get_bool(json, "demo_enabled", &s.demo_enabled);
    s.brightness = brightness > 5 ? 5 : (uint8_t)brightness;  // Clamp before narrowing to 8 bits
    cJSON_Delete(json);
    return save_and_apply(req, &s);
}

static esp_err_t on_trigger(httpd_req_t *req) {
    if (!from_portal(req)) {
        return ESP_OK;
    }
    if (!led_matrix_is_ready() || display_controller_trigger_manual() != ESP_OK) {
        return reply_error(req, "503 Service Unavailable", "The display is not responding");
    }
    return reply_ok(req);
}

static esp_err_t on_wifi(httpd_req_t *req) {
    cJSON *json = read_json(req);
    if (!json) {
        return ESP_OK;
    }
    bool forget = false;
    get_bool(json, "forget", &forget);
    esp_err_t err;
    const char *problem = NULL;
    if (forget) {
        err = wifi_net_forget_home();
        problem = "The settings could not be saved to flash";
    } else {
        wifi_net_status_t now;
        wifi_net_get_status(&now);
        bool enabled = now.enabled;
        get_bool(json, "enabled", &enabled);
        err = wifi_net_set_home(enabled, get_string(json, "ssid"), get_string(json, "password"), &problem);
    }
    cJSON_Delete(json);
    if (err != ESP_OK) {
        return reply_error(req, err == ESP_ERR_INVALID_ARG ? "400 Bad Request" : "500 Internal Server Error", problem);
    }
    return reply_ok(req);  // Applied about a second from now, after this reply has been sent
}

static esp_err_t on_ap(httpd_req_t *req) {
    cJSON *json = read_json(req);
    if (!json) {
        return ESP_OK;
    }
    const char *password = get_string(json, "password");
    const size_t len = password ? strlen(password) : 0;
    if (len < SETTINGS_AP_PASSWORD_MIN || len > SETTINGS_AP_PASSWORD_MAX) {
        cJSON_Delete(json);
        return reply_error(req, "400 Bad Request", "The password must have 8 to 63 characters");
    }
    settings_t s;
    settings_get(&s);
    strlcpy(s.ap_password, password, sizeof(s.ap_password));
    cJSON_Delete(json);
    if (settings_save(&s) != ESP_OK) {
        return reply_error(req, "500 Internal Server Error", "The password could not be saved to flash");
    }
    wifi_net_reload_ap();
    return reply_ok(req);
}

static esp_err_t on_log_stream(httpd_req_t *req) {
    cJSON *json = read_json(req);
    if (!json) {
        return ESP_OK;
    }
    bool enabled = false;
    uint32_t port = 514;
    get_bool(json, "enabled", &enabled);
    get_uint(json, "port", &port);
    const esp_err_t err = port > 65535 ? ESP_ERR_INVALID_ARG
                                       : portal_logs_set_stream(enabled, get_string(json, "host"), (uint16_t)port);
    cJSON_Delete(json);
    if (err != ESP_OK) {
        return reply_error(req, err == ESP_ERR_INVALID_ARG ? "400 Bad Request" : "500 Internal Server Error",
                           err == ESP_ERR_INVALID_ARG ? "Enter a valid host and port" : "The setting could not be saved");
    }
    return reply_ok(req);
}

static esp_err_t on_alerts(httpd_req_t *req) {
    cJSON *json = read_json(req);
    if (!json) {
        return ESP_OK;
    }
    alerts_status_t now;
    alerts_get_status(&now);
    bool enabled = now.enabled;
    get_bool(json, "enabled", &enabled);
    const char *problem = NULL;
    const esp_err_t err = alerts_configure(enabled, get_string(json, "url"), get_string(json, "auth"), &problem);
    cJSON_Delete(json);
    if (err != ESP_OK) {
        return reply_error(req, err == ESP_ERR_INVALID_ARG ? "400 Bad Request" : "500 Internal Server Error", problem);
    }
    return reply_ok(req);
}

static esp_err_t on_alerts_test(httpd_req_t *req) {
    if (!from_portal(req)) {
        return ESP_OK;
    }
    const esp_err_t err = alerts_send_test();
    if (err != ESP_OK) {
        return reply_error(req, "400 Bad Request", err == ESP_ERR_INVALID_ARG ? "Save a webhook address first" : "Alerts are not running");
    }
    return reply_ok(req);
}

static esp_err_t on_github_check(httpd_req_t *req) {
    if (!from_portal(req)) {
        return ESP_OK;
    }
    wifi_net_status_t home;
    wifi_net_get_status(&home);
    if (!home.connected) {
        return reply_error(req, "409 Conflict", "Connect the device to home Wi-Fi first");
    }
    return ota_github_check() == ESP_OK ? reply_ok(req) : reply_error(req, "409 Conflict", "A check or update is already running");
}

static esp_err_t on_github_install(httpd_req_t *req) {
    if (!from_portal(req)) {
        return ESP_OK;
    }
    return ota_github_install() == ESP_OK ? reply_ok(req)
                                          : reply_error(req, "409 Conflict", "Check for updates first, or wait for the running update");
}

static esp_err_t on_ota(httpd_req_t *req) {
    return from_portal(req) ? ota_update_http_handler(req) : ESP_OK;
}

static esp_err_t on_clear_crash(httpd_req_t *req) {
    if (!from_portal(req)) {
        return ESP_OK;
    }
    return crash_info_clear() == ESP_OK ? reply_ok(req)
                                        : reply_error(req, "500 Internal Server Error", "The crash record could not be erased");
}

// ---------------------------------------------------------------------------
// Server
// ---------------------------------------------------------------------------

static void beat(void *arg) {
    (void)arg;
    const uint32_t now = now_ms();
    s_last_beat_ms = now ? now : 1;
}

bool portal_is_healthy(void) {
    if (!s_server) {
        return false;
    }
    const uint32_t last = s_last_beat_ms;
    httpd_queue_work(s_server, beat, NULL);  // Answered by the server task, so a stuck server is noticed
    return last && now_ms() - last < 15000;  // Longer than waiting out two vanished clients
}

esp_err_t portal_start(void) {
    if (s_server) {
        return ESP_OK;
    }
    static const httpd_uri_t ROUTES[] = {
        {.uri = "/", .method = HTTP_GET, .handler = on_index},
        {.uri = "/api/status", .method = HTTP_GET, .handler = on_status},
        {.uri = "/api/health", .method = HTTP_GET, .handler = on_health},
        {.uri = "/api/logs", .method = HTTP_GET, .handler = on_logs},
        {.uri = "/api/config", .method = HTTP_POST, .handler = on_config},
        {.uri = "/api/trigger", .method = HTTP_POST, .handler = on_trigger},
        {.uri = "/api/wifi", .method = HTTP_POST, .handler = on_wifi},
        {.uri = "/api/ap", .method = HTTP_POST, .handler = on_ap},
        {.uri = "/api/log-stream", .method = HTTP_POST, .handler = on_log_stream},
        {.uri = "/api/crash/clear", .method = HTTP_POST, .handler = on_clear_crash},
        {.uri = "/api/alerts", .method = HTTP_POST, .handler = on_alerts},
        {.uri = "/api/alerts/test", .method = HTTP_POST, .handler = on_alerts_test},
        {.uri = "/api/github/check", .method = HTTP_POST, .handler = on_github_check},
        {.uri = "/api/github/install", .method = HTTP_POST, .handler = on_github_install},
        {.uri = "/api/ota", .method = HTTP_POST, .handler = on_ota},
    };
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.stack_size = 8192;
    config.lru_purge_enable = true;
    config.max_uri_handlers = sizeof(ROUTES) / sizeof(ROUTES[0]) + 4;

    esp_err_t err = httpd_start(&s_server, &config);
    if (err != ESP_OK) {
        s_server = NULL;
        ESP_LOGE(TAG, "Web server not started: %s", esp_err_to_name(err));
        return err;
    }
    for (size_t i = 0; i < sizeof(ROUTES) / sizeof(ROUTES[0]); ++i) {
        err = httpd_register_uri_handler(s_server, &ROUTES[i]);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Cannot serve %s: %s", ROUTES[i].uri, esp_err_to_name(err));
            const httpd_handle_t incomplete = s_server;
            s_server = NULL;  // First, so the health check stops using it: a portal with missing parts is not healthy
            httpd_stop(incomplete);
            return err;
        }
    }
    return ESP_OK;
}
