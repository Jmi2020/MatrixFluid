/**
 * @file fluid_logic.h
 * @brief Hardware-independent fluid level rules (host-testable, no ESP-IDF includes)
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Ordered from best to worst, so a larger value is always a lower tank. */
typedef enum {
    FLUID_LEVEL_FULL = 0,
    FLUID_LEVEL_ABOVE_HALF = 1,
    FLUID_LEVEL_BELOW_HALF = 2,
    FLUID_LEVEL_NEAR_EMPTY = 3,
    FLUID_LEVEL_EMPTY = 4,        ///< Every installed sensor is dry
    FLUID_LEVEL_SENSOR_ERROR = 5  ///< A higher sensor is wet while a lower one is dry
} fluid_level_t;

/** Sensor positions, top of the tank first. */
enum {
    FLUID_IDX_FULL = 0,
    FLUID_IDX_HALF,
    FLUID_IDX_LOW,
    FLUID_IDX_RESERVE,
    FLUID_SENSOR_COUNT
};
#define FLUID_BIT(idx) (1u << (idx))

/** Level for a set of wet/dry readings, considering only the sensors in installed_mask. */
fluid_level_t fluid_logic_level(const bool wet[FLUID_SENSOR_COUNT], uint8_t installed_mask);

/** Short text for the 8x8 matrix. */
const char *fluid_logic_caption(fluid_level_t level);

/** How long a new level must hold, without interruption, before it is believed. */
uint32_t fluid_logic_hold_ms(fluid_level_t from, fluid_level_t to);

typedef struct {
    fluid_level_t stable;
    fluid_level_t candidate;
    uint32_t candidate_since_ms;
    uint32_t start_ms;
    uint32_t settle_ms;
    bool settled;
} fluid_filter_t;

/** For settle_ms after start, changes are accepted at once while the sensors power up. */
void fluid_filter_init(fluid_filter_t *f, fluid_level_t first, uint32_t now_ms, uint32_t settle_ms);

/** Feed one reading. Returns true when f->stable changed. */
bool fluid_filter_update(fluid_filter_t *f, fluid_level_t raw, uint32_t now_ms);

#ifdef __cplusplus
}
#endif
