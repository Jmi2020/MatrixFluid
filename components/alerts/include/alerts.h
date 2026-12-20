/**
 * @file alerts.h
 * @brief Sends a webhook when the tank is low and home Wi-Fi is available
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ALERTS_URL_MAX  255
#define ALERTS_AUTH_MAX 255

typedef struct {
    bool enabled;
    bool has_url;
    bool has_auth;
    bool sending;
    char host[64];          ///< Only the host: webhook addresses usually contain a secret
    int64_t last_sent;      ///< UTC seconds of the last delivered low alert, 0 if none or unknown
    char last_result[96];   ///< Outcome of the latest attempt since start-up, or ""
} alerts_status_t;

esp_err_t alerts_init(bool (*is_online)(void));
void alerts_get_status(alerts_status_t *out);

/** url or auth NULL keeps the saved value, "" removes it. A new url without auth also removes the auth. On failure *problem explains why. */
esp_err_t alerts_configure(bool enabled, const char *url, const char *auth, const char **problem);

/** Send a test message in the background. The outcome appears in last_result. */
esp_err_t alerts_send_test(void);

#ifdef __cplusplus
}
#endif
