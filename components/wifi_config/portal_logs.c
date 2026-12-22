#include "portal_logs.h"
#include "portal.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include "nvs.h"

static const char *TAG = "portal_logs";

#define LINE_MAX_BYTES   256
#define QUEUE_LENGTH     32
#define STREAM_STACK     4096
#define NVS_NAMESPACE    "wifi_sta"   // Same place as earlier firmware, so saved settings still load
#define NVS_KEY          "log_sink"

typedef struct {
    bool enabled;
    char host[LOG_STREAM_HOST_MAX];
    uint16_t port;
} stream_config_t;  // Stored as a blob: do not change the layout

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static char s_ring[PORTAL_LOG_BYTES];
static size_t s_head;
static bool s_wrapped;
static vprintf_like_t s_console;

// Guarded by s_mux
static stream_config_t s_config = {.port = 514};
static uint32_t s_generation;   // Bumped whenever the destination or network changes
static bool s_network_up;
static bool s_active;
static uint32_t s_dropped;

static QueueHandle_t s_queue;   // Heap-allocated lines. Created the first time streaming is enabled

static void ring_write(const char *data, size_t len) {
    portENTER_CRITICAL(&s_mux);
    for (size_t i = 0; i < len; ++i) {
        s_ring[s_head] = data[i];
        if (++s_head == sizeof(s_ring)) {
            s_head = 0;
            s_wrapped = true;
        }
    }
    portEXIT_CRITICAL(&s_mux);
}

static void count_drop(void) {
    portENTER_CRITICAL(&s_mux);
    s_dropped++;
    portEXIT_CRITICAL(&s_mux);
}

// Runs on the stack of whichever task is logging, so keep it small.
static int log_hook(const char *fmt, va_list args) {
    va_list copy;
    va_copy(copy, args);
    {
        char line[LINE_MAX_BYTES];
        int len = vsnprintf(line, sizeof(line), fmt, copy);
        if (len > 0) {
            if (len >= (int)sizeof(line)) {
                len = sizeof(line) - 1;
            }
            ring_write(line, (size_t)len);

            portENTER_CRITICAL(&s_mux);
            const bool stream = s_config.enabled && s_network_up && s_queue;
            portEXIT_CRITICAL(&s_mux);
            if (stream) {
                char *heap_line = strdup(line);
                if (!heap_line || xQueueSend(s_queue, &heap_line, 0) != pdTRUE) {
                    free(heap_line);
                    count_drop();
                }
            }
        }
    }
    va_end(copy);
    return s_console ? s_console(fmt, args) : vprintf(fmt, args);
}

static bool resolve(const stream_config_t *cfg, struct sockaddr_in *out) {
    const struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_DGRAM};
    struct addrinfo *res = NULL;
    if (getaddrinfo(cfg->host, NULL, &hints, &res) != 0 || !res) {
        return false;
    }
    memcpy(out, res->ai_addr, sizeof(*out));
    out->sin_port = htons(cfg->port);
    freeaddrinfo(res);
    return true;
}

// The only task that ever touches the socket. Others just bump s_generation.
static void stream_task(void *arg) {
    (void)arg;
    int sock = -1;
    uint32_t seen = 0;
    struct sockaddr_in dest;
    TickType_t retry_after = 0;

    while (1) {
        char *line = NULL;
        if (xQueueReceive(s_queue, &line, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        portENTER_CRITICAL(&s_mux);
        const stream_config_t cfg = s_config;
        const uint32_t generation = s_generation;
        const bool usable = cfg.enabled && s_network_up;
        portEXIT_CRITICAL(&s_mux);

        if (generation != seen && sock >= 0) {
            close(sock);
            sock = -1;
        }
        if (generation != seen) {
            seen = generation;
            retry_after = 0;
        }

        bool sent = false;
        if (usable) {
            const TickType_t now = xTaskGetTickCount();
            if (sock < 0 && (retry_after == 0 || (int32_t)(now - retry_after) >= 0)) {
                if (resolve(&cfg, &dest)) {
                    sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
                }
                if (sock >= 0) {
                    const int on = 1;
                    setsockopt(sock, SOL_SOCKET, SO_BROADCAST, &on, sizeof(on));
                } else {
                    retry_after = now + pdMS_TO_TICKS(10000);
                }
            }
            if (sock >= 0) {
                sent = sendto(sock, line, strlen(line), 0, (struct sockaddr *)&dest, sizeof(dest)) >= 0;
            }
        }
        free(line);

        portENTER_CRITICAL(&s_mux);
        s_active = sent;
        if (!sent) {
            s_dropped++;
        }
        portEXIT_CRITICAL(&s_mux);
    }
}

static esp_err_t ensure_stream_task(void) {
    if (s_queue) {
        return ESP_OK;
    }
    QueueHandle_t q = xQueueCreate(QUEUE_LENGTH, sizeof(char *));
    if (!q) {
        return ESP_ERR_NO_MEM;
    }
    s_queue = q;
    if (xTaskCreate(stream_task, "log_stream", STREAM_STACK, NULL, 3, NULL) != pdPASS) {
        s_queue = NULL;
        vQueueDelete(q);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

static void set_config(const stream_config_t *cfg) {
    portENTER_CRITICAL(&s_mux);
    s_config = *cfg;
    s_active = false;
    s_generation++;
    portEXIT_CRITICAL(&s_mux);
}

void portal_logs_init(void) {
    stream_config_t cfg = {.port = 514};
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
        stream_config_t saved;
        size_t len = sizeof(saved);
        if (nvs_get_blob(h, NVS_KEY, &saved, &len) == ESP_OK && len == sizeof(saved)) {
            saved.host[sizeof(saved.host) - 1] = '\0';
            cfg = saved;
        }
        nvs_close(h);
    }
    cfg.enabled = cfg.enabled && cfg.host[0];
    set_config(&cfg);
    if (cfg.enabled && ensure_stream_task() != ESP_OK) {
        ESP_LOGW(TAG, "Log streaming not started: out of memory");
    }
    s_console = esp_log_set_vprintf(log_hook);
    ESP_LOGI(TAG, "Keeping the log for the portal");  // Uses the hook once while its start-up step is still marked
}

size_t portal_logs_copy(char *dest, size_t size) {
    if (!dest || size == 0) {
        return 0;
    }
    portENTER_CRITICAL(&s_mux);
    const size_t used = s_wrapped ? sizeof(s_ring) : s_head;
    const size_t want = used < size - 1 ? used : size - 1;
    size_t at = (s_head + sizeof(s_ring) - want) % sizeof(s_ring);
    for (size_t i = 0; i < want; ++i) {
        dest[i] = s_ring[at];
        at = (at + 1) % sizeof(s_ring);
    }
    portEXIT_CRITICAL(&s_mux);
    dest[want] = '\0';
    return want;
}

esp_err_t portal_logs_set_stream(bool enabled, const char *host, uint16_t port) {
    stream_config_t cfg = {.enabled = enabled, .port = port ? port : 514};
    if (enabled && (!host || !host[0] || strlen(host) >= sizeof(cfg.host))) {
        return ESP_ERR_INVALID_ARG;
    }
    if (host) {
        strlcpy(cfg.host, host, sizeof(cfg.host));
    }

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_blob(h, NVS_KEY, &cfg, sizeof(cfg));
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    if (err == ESP_OK && enabled) {
        err = ensure_stream_task();
    }
    if (err == ESP_OK) {
        set_config(&cfg);
    }
    return err;
}

void portal_logs_get_stream(log_stream_status_t *out) {
    memset(out, 0, sizeof(*out));
    portENTER_CRITICAL(&s_mux);
    out->enabled = s_config.enabled;
    out->active = s_active;
    out->port = s_config.port;
    out->dropped = s_dropped;
    memcpy(out->host, s_config.host, sizeof(out->host));
    portEXIT_CRITICAL(&s_mux);
}

void portal_logs_network_changed(bool up) {
    portENTER_CRITICAL(&s_mux);
    s_network_up = up;
    s_active = false;
    s_generation++;
    portEXIT_CRITICAL(&s_mux);
}
