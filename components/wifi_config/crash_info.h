/** @file crash_info.h  Why the device last restarted. */
#pragma once

#include <stdbool.h>
#include "esp_err.h"

typedef struct {
    const char *restart_reason;
    bool unexpected;        ///< The last restart was a crash, hang or power problem
    bool has_crash;         ///< A crash record is stored in flash (possibly from an earlier start)
    char crash_task[16];
    char crash_reason[160];
} crash_info_t;

const crash_info_t *crash_info_get(void);
/** True if a crash record may be stored but was not read, because reading it crashed the device. */
bool crash_info_record_unreadable(void);
esp_err_t crash_info_clear(void);
