/**
 * @file alert_logic.h
 * @brief Decides when a low-level alert is due (host-testable, no ESP-IDF includes)
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "fluid_logic.h"

#define ALERT_REMINDER_S   (24 * 3600)  // At most one reminder a day while the tank stays low
#define ALERT_REARM_S      600          // Not low for this long: the next drop alerts again at once
#define ALERT_CLOCK_WAIT_S 30           // After going online, wait this long for the clock

/** Saved to flash, because the vehicle cuts the power after every drive. */
typedef struct {
    bool sent;           ///< An alert was delivered for the current low episode
    int64_t sent_epoch;  ///< When, in UTC seconds. 0 if the clock was not set yet
} alert_saved_t;

typedef struct {
    alert_saved_t saved;
    uint32_t ok_since_s;       ///< Uptime when the level stopped being low, 0 if it is low
    uint32_t retry_at_s;       ///< Uptime of the next attempt after a failure
    unsigned failures;
} alert_state_t;

typedef struct {
    fluid_level_t level;
    uint32_t uptime_s;
    int64_t epoch;             ///< UTC seconds, or 0 while the clock is not set
    bool online;
    uint32_t online_for_s;
} alert_input_t;

typedef enum {
    ALERT_NOTHING,
    ALERT_SAVE,   ///< state->saved changed: write it to flash
    ALERT_SEND    ///< Send now, then call alert_logic_result()
} alert_action_t;

bool alert_logic_is_low(fluid_level_t level);
alert_action_t alert_logic_step(alert_state_t *state, const alert_input_t *in);
/** Record the outcome of a send. Returns true if state->saved changed. */
bool alert_logic_result(alert_state_t *state, const alert_input_t *in, bool delivered);
