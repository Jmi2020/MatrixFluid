/** @file portal.h  Web portal, recent logs and restart diagnostics. */
#pragma once

#include <stdbool.h>
#include "display_controller.h"
#include "esp_err.h"
#include "settings.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Start keeping log output for the portal. Call after settings_init(). */
void portal_logs_init(void);

/** Read and log why the device last restarted. Call once, early. */
void crash_info_init(void);

/** Call first in app_main(). Returns crash_info_is_crash_loop(). */
bool crash_info_count_restart(void);

/** True after several crashes or hangs in a row: start only what is needed to repair the device. */
bool crash_info_is_crash_loop(void);
/** True if safe mode itself crashed as well: start nothing but our own network, the portal and updates. */
bool crash_info_safe_mode_crashes(void);
/** Call after running normally for a while, so that later crashes start a new count. */
void crash_info_mark_stable(void);

esp_err_t portal_start(void);

/** True if the web server's own task has run recently (not just that it was started). */
bool portal_is_healthy(void);

display_controller_config_t portal_display_config(const settings_t *settings);

#ifdef __cplusplus
}
#endif
