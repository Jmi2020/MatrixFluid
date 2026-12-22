/**
 * @file settings.h
 * @brief User settings that survive power-off (stored in NVS)
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SETTINGS_AP_PASSWORD_DEFAULT "fluid123"
#define SETTINGS_AP_PASSWORD_MIN     8
#define SETTINGS_AP_PASSWORD_MAX     63

typedef struct {
    bool periodic_enabled;
    uint32_t interval_s;      ///< 60..3600
    uint32_t duration_s;      ///< 1..30
    uint8_t brightness;       ///< 1..5 (safety limit)
    bool manual_enabled;
    bool demo_enabled;
    char ap_password[SETTINGS_AP_PASSWORD_MAX + 1];
} settings_t;

/** Initialise NVS and load the settings. Defaults are used for anything missing or invalid. */
esp_err_t settings_init(void);

void settings_get(settings_t *out);

/** Clamp, write to flash, then make current. On failure the previous settings stay in effect. */
esp_err_t settings_save(const settings_t *in);

#ifdef __cplusplus
}
#endif
