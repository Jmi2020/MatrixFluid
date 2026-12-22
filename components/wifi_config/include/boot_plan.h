/**
 * @file boot_plan.h  How much to start after crashes in a row (host-testable, no ESP-IDF includes).
 *
 * The device's own network, the portal and updates always start. On top of that:
 * - Fewer than 4 crashes or hangs in a row: normal mode, everything starts.
 * - 4 or 5: safe mode. Only optional steps run that help repair the device, and none that crashed
 *   or hung the device while starting earlier in the series.
 * - 6 or more: last-resort mode, because safe mode crashed too. Each optional step still runs, but at
 *   most once in this mode, so that whatever crashed it is soon left out.
 *
 * Blame means "what app_main was starting when the device crashed or hung". Other tasks, such as Wi-Fi
 * and the web server, already run by then, so their crash can blame a step by mistake. That only
 * leaves the step out for the rest of the series.
 *
 * The record survives crashes and restarts but not power-off. A restart that was not a crash ends the
 * series, as does running normally for a while (boot_stable()). A drop in the supply voltage changes
 * nothing: it says nothing about the software.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum { BOOT_NORMAL, BOOT_SAFE, BOOT_LAST_RESORT } boot_mode_t;

/** Optional start-up steps. Each one finishes before the next starts. */
typedef enum {
    BOOT_STEP_LEDS = 1u << 0,          ///< Start the LED driver and switch the LEDs off
    BOOT_STEP_LOGS = 1u << 1,          ///< Keep log output for the portal (installs a log hook)
    BOOT_STEP_CRASH_RECORD = 1u << 2,  ///< Read the crash record from flash
} boot_step_t;

#define BOOT_STEPS_ALL (BOOT_STEP_LEDS | BOOT_STEP_LOGS | BOOT_STEP_CRASH_RECORD)

typedef enum {
    RESTART_CRASH,       ///< Panic or watchdog
    RESTART_POWER_DIP,   ///< Brownout
    RESTART_OTHER,       ///< Power on, requested restart, USB or reset pin
} restart_kind_t;

typedef struct {
    uint32_t crashes;  ///< Crashes or hangs in a row
    uint32_t running;  ///< The step that was starting, or 0
    uint32_t blamed;   ///< Steps that were starting when the device crashed or hung
    uint32_t tried;    ///< Steps already started once in last-resort mode
} boot_record_t;

/** False if the record holds values these rules never write, for example another version's record
 * after a rollback and back. Such a record must be cleared with boot_stable() before use. */
bool boot_record_usable(const boot_record_t *r);

/** Update the record for the restart that just happened. Call once, first. */
void boot_restarted(boot_record_t *r, restart_kind_t kind);

boot_mode_t boot_mode(const boot_record_t *r);

/** True if `step` should run now. If so, it is marked as running: call boot_step_end() after it. */
bool boot_step_begin(boot_record_t *r, boot_step_t step);
void boot_step_end(boot_record_t *r);

/** The device has run normally for a while: a later crash starts a new series. */
void boot_stable(boot_record_t *r);

/** Name for the portal, such as "LEDs". */
const char *boot_step_name(boot_step_t step);

#ifdef __cplusplus
}
#endif
