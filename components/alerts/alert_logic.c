#include "alert_logic.h"

bool alert_logic_is_low(fluid_level_t level) {
    return level == FLUID_LEVEL_NEAR_EMPTY || level == FLUID_LEVEL_EMPTY;
}

alert_action_t alert_logic_step(alert_state_t *st, const alert_input_t *in) {
    if (in->level == FLUID_LEVEL_SENSOR_ERROR) {
        return ALERT_NOTHING;  // Says nothing about the level, in either direction
    }

    if (!alert_logic_is_low(in->level)) {
        st->failures = 0;
        st->retry_at_s = 0;
        if (st->ok_since_s == 0) {
            st->ok_since_s = in->uptime_s ? in->uptime_s : 1;
        }
        // Sloshing around the sensor must not count as a refill, so the level has to stay up.
        if (st->saved.sent && in->uptime_s - st->ok_since_s >= ALERT_REARM_S) {
            st->saved = (alert_saved_t){0};
            return ALERT_SAVE;
        }
        return ALERT_NOTHING;
    }
    st->ok_since_s = 0;

    if (st->saved.sent && in->epoch) {
        if (st->saved.sent_epoch == 0 || st->saved.sent_epoch > in->epoch) {
            st->saved.sent_epoch = in->epoch;  // Sent before the clock was set: count the day from now
            return ALERT_SAVE;
        }
    }
    const bool due = !st->saved.sent || (in->epoch && in->epoch - st->saved.sent_epoch >= ALERT_REMINDER_S);
    if (!due || !in->online || in->uptime_s < st->retry_at_s) {
        return ALERT_NOTHING;
    }
    if (!in->epoch && in->online_for_s < ALERT_CLOCK_WAIT_S) {
        return ALERT_NOTHING;
    }
    return ALERT_SEND;
}

bool alert_logic_result(alert_state_t *st, const alert_input_t *in, bool delivered) {
    if (delivered) {
        st->failures = 0;
        st->retry_at_s = 0;
        st->saved = (alert_saved_t){.sent = true, .sent_epoch = in->epoch};
        return true;
    }
    static const uint32_t DELAY_S[] = {60, 300, 900, 3600};
    const unsigned last = sizeof(DELAY_S) / sizeof(DELAY_S[0]) - 1;
    st->retry_at_s = in->uptime_s + DELAY_S[st->failures < last ? st->failures : last];
    st->failures++;
    return false;
}
