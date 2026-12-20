#include "fluid_logic.h"

#define DEFAULT_HOLD_MS 5000

fluid_level_t fluid_logic_level(const bool wet[FLUID_SENSOR_COUNT], uint8_t installed_mask) {
    int highest_wet = -1;

    for (int i = 0; i < FLUID_SENSOR_COUNT; ++i) {
        if (!(installed_mask & FLUID_BIT(i))) {
            continue;
        }
        if (!wet[i]) {
            if (highest_wet >= 0) {
                return FLUID_LEVEL_SENSOR_ERROR;  // wet above dry is physically impossible
            }
        } else if (highest_wet < 0) {
            highest_wet = i;
        }
    }

    switch (highest_wet) {
        case FLUID_IDX_FULL: return FLUID_LEVEL_FULL;
        case FLUID_IDX_HALF: return FLUID_LEVEL_ABOVE_HALF;
        case FLUID_IDX_LOW:  return FLUID_LEVEL_BELOW_HALF;
        case FLUID_IDX_RESERVE:
            // Without a sensor between half and reserve, "reserve wet" only means "below half".
            return (installed_mask & FLUID_BIT(FLUID_IDX_LOW)) ? FLUID_LEVEL_NEAR_EMPTY
                                                               : FLUID_LEVEL_BELOW_HALF;
        default: return FLUID_LEVEL_EMPTY;
    }
}

const char *fluid_logic_caption(fluid_level_t level) {
    switch (level) {
        case FLUID_LEVEL_FULL:       return "FULL";
        case FLUID_LEVEL_ABOVE_HALF: return ">50%";
        case FLUID_LEVEL_BELOW_HALF: return "<50%";
        case FLUID_LEVEL_NEAR_EMPTY:
        case FLUID_LEVEL_EMPTY:      return "LOW";
        default:                     return "SENSOR";
    }
}

// TODO(owner): tune to how your tank sloshes. `from`/`to` let you treat directions differently,
// e.g. believe a refill quickly but a drop slowly, or wait longer before reporting SENSOR_ERROR.
uint32_t fluid_logic_hold_ms(fluid_level_t from, fluid_level_t to) {
    (void)from;
    (void)to;
    return DEFAULT_HOLD_MS;
}

void fluid_filter_init(fluid_filter_t *f, fluid_level_t first, uint32_t now_ms, uint32_t settle_ms) {
    f->stable = first;
    f->candidate = first;
    f->candidate_since_ms = now_ms;
    f->start_ms = now_ms;
    f->settle_ms = settle_ms;
    f->settled = (settle_ms == 0);
}

bool fluid_filter_update(fluid_filter_t *f, fluid_level_t raw, uint32_t now_ms) {
    // Latched, so the 49-day wrap of now_ms cannot reopen the settling window.
    if (!f->settled && (uint32_t)(now_ms - f->start_ms) >= f->settle_ms) {
        f->settled = true;
    }
    if (raw != f->candidate) {
        f->candidate = raw;
        f->candidate_since_ms = now_ms;
    }
    if (raw == f->stable) {
        return false;
    }
    if (f->settled &&
        (uint32_t)(now_ms - f->candidate_since_ms) < fluid_logic_hold_ms(f->stable, raw)) {
        return false;
    }
    f->stable = raw;
    return true;
}
