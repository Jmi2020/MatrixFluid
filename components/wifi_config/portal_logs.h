/** @file portal_logs.h  Keeps recent log output for the portal and optionally streams it over UDP. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#define PORTAL_LOG_BYTES    8192
#define LOG_STREAM_HOST_MAX 64

typedef struct {
    bool enabled;
    bool active;        ///< The last line was sent successfully
    char host[LOG_STREAM_HOST_MAX];
    uint16_t port;
    uint32_t dropped;
} log_stream_status_t;

/** Copies the newest output, NUL-terminated. Returns its length. */
size_t portal_logs_copy(char *dest, size_t size);
/** Saved to flash. The stream restarts with the new destination. */
esp_err_t portal_logs_set_stream(bool enabled, const char *host, uint16_t port);
void portal_logs_get_stream(log_stream_status_t *out);
void portal_logs_network_changed(bool up);
