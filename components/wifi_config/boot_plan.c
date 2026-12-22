/** @file boot_plan.c  How much to start after crashes in a row. See boot_plan.h. */
#include "boot_plan.h"

#define SAFE_MODE_AFTER    4  // Crashes in a row
#define LAST_RESORT_AFTER  6  // Two more, in safe mode

void boot_restarted(boot_record_t *r, restart_kind_t kind) {
    switch (kind) {
        case RESTART_CRASH:
            r->blamed |= r->running & BOOT_STEPS_ALL;
            if (r->crashes < UINT32_MAX) {
                r->crashes++;
            }
            break;
        case RESTART_POWER_DIP:
            break;
        default:
            boot_stable(r);
            break;
    }
    r->running = 0;
}

boot_mode_t boot_mode(const boot_record_t *r) {
    if (r->crashes >= LAST_RESORT_AFTER) {
        return BOOT_LAST_RESORT;
    }
    return r->crashes >= SAFE_MODE_AFTER ? BOOT_SAFE : BOOT_NORMAL;
}

bool boot_record_usable(const boot_record_t *r) {
    const bool one_step = (r->running & (r->running - 1)) == 0;  // Steps run one at a time
    return one_step && ((r->running | r->blamed | r->tried) & ~(uint32_t)BOOT_STEPS_ALL) == 0;
}

bool boot_step_begin(boot_record_t *r, boot_step_t step) {
    const boot_mode_t mode = boot_mode(r);
    if (mode != BOOT_NORMAL && (r->blamed & step)) {
        return false;
    }
    if (mode == BOOT_LAST_RESORT) {
        if (r->tried & step) {
            return false;
        }
        r->tried |= step;
    }
    r->running = step;
    return true;
}

void boot_step_end(boot_record_t *r) {
    r->running = 0;
}

void boot_stable(boot_record_t *r) {
    r->crashes = r->running = r->blamed = r->tried = 0;
}

/** The portal page looks for these names (index.html): change both together. */
const char *boot_step_name(boot_step_t step) {
    switch (step) {
        case BOOT_STEP_LEDS:         return "LEDs";
        case BOOT_STEP_LOGS:         return "log";
        case BOOT_STEP_CRASH_RECORD: return "crash record";
        default:                     return "?";
    }
}
