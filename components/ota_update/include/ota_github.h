/**
 * @file ota_github.h
 * @brief Update from the newest GitHub release. Never installs anything by itself.
 */
#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    OTA_GITHUB_IDLE,
    OTA_GITHUB_CHECKING,
    OTA_GITHUB_UP_TO_DATE,
    OTA_GITHUB_AVAILABLE,
    OTA_GITHUB_INSTALLING,
    OTA_GITHUB_RESTARTING,
    OTA_GITHUB_FAILED
} ota_github_state_t;

typedef struct {
    ota_github_state_t state;
    char release[32];   ///< Version of the newest release, once known
    int percent;        ///< Progress while installing
    char error[96];
} ota_github_status_t;

/** Both return at once. Follow the result with ota_github_get_status(). */
esp_err_t ota_github_check(void);
/** Installs the newest release. Only allowed after a check found a newer version. */
esp_err_t ota_github_install(void);

void ota_github_get_status(ota_github_status_t *out);
const char *ota_github_state_name(ota_github_state_t state);

#ifdef __cplusplus
}
#endif
