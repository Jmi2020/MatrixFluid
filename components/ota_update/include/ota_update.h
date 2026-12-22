/**
 * @file ota_update.h
 * @brief Firmware updates over HTTP, with automatic rollback of images that do not work
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"
#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Must return true once everything needed to update the device again is running. */
typedef bool (*ota_health_check_t)(void);

typedef struct {
    char version[32];
    char built[32];
    char slot[17];
    bool confirming;            ///< Running a new image that has not been confirmed yet
    bool busy;                  ///< An update is being written, or a restart is pending
    char rolled_back[32];       ///< Version that was rejected and rolled back, or ""
    char last_error[96];        ///< Why the last update attempt failed, or ""
} ota_status_t;

/**
 * If this is the first start of a new image, watch `check`. The image is confirmed when it
 * stays healthy, and rolled back if that has not happened within timeout_s.
 */
esp_err_t ota_update_start_gate(ota_health_check_t check, unsigned timeout_s);

void ota_update_get_status(ota_status_t *out);

/** True while flash is being written or a restart is pending. */
bool ota_update_busy(void);

/** POST handler: the request body is the raw firmware .bin. The caller checks where it came from. */
esp_err_t ota_update_http_handler(httpd_req_t *req);

#ifdef __cplusplus
}
#endif
