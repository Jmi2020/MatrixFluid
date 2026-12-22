/** @file portal.h  Web portal, recent logs and restart diagnostics. */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "boot_plan.h"
#include "display_controller.h"
#include "esp_err.h"
#include "settings.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Start keeping log output for the portal. Call after settings_init(). */
void portal_logs_init(void);

/** Call first in app_main(): counts crashes in a row and returns how much to start (see boot_plan.h). */
boot_mode_t crash_info_count_restart(void);
boot_mode_t crash_info_mode(void);

/** True if the optional `step` should run now. Then call crash_info_step_end() once it has finished. */
bool crash_info_step_begin(boot_step_t step);
void crash_info_step_end(void);
/** Optional steps left out in this start (boot_step_t bits). */
uint32_t crash_info_left_out(void);
/** Optional steps that crashed or hung the device while starting, in this series of crashes. */
uint32_t crash_info_crashed_steps(void);

/** Log why the device last restarted. Call after portal_logs_init(), so that the portal keeps the line. */
void crash_info_init(void);
/** Read the crash record from flash: the optional step BOOT_STEP_CRASH_RECORD. */
void crash_info_read_record(void);
/** Call after running normally for a while, so that later crashes start a new count. */
void crash_info_mark_stable(void);

esp_err_t portal_start(void);

/** True if the web server's own task has run recently (not just that it was started). */
bool portal_is_healthy(void);

display_controller_config_t portal_display_config(const settings_t *settings);

#ifdef __cplusplus
}
#endif
