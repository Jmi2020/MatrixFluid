#include "fluid_logic.h"
#include <stdio.h>
#include <string.h>

static int failures, checks;
#define CHECK(c) do { ++checks; if (!(c)) { ++failures; printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)
#define TWO  (FLUID_BIT(FLUID_IDX_HALF) | FLUID_BIT(FLUID_IDX_RESERVE))
#define FOUR 0x0F

static fluid_level_t lvl(int full, int half, int low, int reserve, uint8_t mask) {
    bool w[FLUID_SENSOR_COUNT] = {full, half, low, reserve};
    return fluid_logic_level(w, mask);
}

int main(void) {
    // Two sensors (as wired in the Jeep): every combination, whatever the unused inputs read.
    for (int junk = 0; junk < 4; ++junk) {
        int f = junk & 1, l = junk >> 1;
        CHECK(lvl(f, 1, l, 1, TWO) == FLUID_LEVEL_ABOVE_HALF);
        CHECK(lvl(f, 0, l, 1, TWO) == FLUID_LEVEL_BELOW_HALF);
        CHECK(lvl(f, 0, l, 0, TWO) == FLUID_LEVEL_EMPTY);
        CHECK(lvl(f, 1, l, 0, TWO) == FLUID_LEVEL_SENSOR_ERROR);
    }
    // Four sensors: exactly five of the sixteen combinations are valid.
    int valid = 0;
    for (int b = 0; b < 16; ++b) {
        valid += lvl(b >> 3 & 1, b >> 2 & 1, b >> 1 & 1, b & 1, FOUR) != FLUID_LEVEL_SENSOR_ERROR;
    }
    CHECK(valid == 5);
    CHECK(lvl(1, 1, 1, 1, FOUR) == FLUID_LEVEL_FULL);
    CHECK(lvl(0, 1, 1, 1, FOUR) == FLUID_LEVEL_ABOVE_HALF);
    CHECK(lvl(0, 0, 1, 1, FOUR) == FLUID_LEVEL_BELOW_HALF);
    CHECK(lvl(0, 0, 0, 1, FOUR) == FLUID_LEVEL_NEAR_EMPTY);
    CHECK(lvl(0, 0, 0, 0, FOUR) == FLUID_LEVEL_EMPTY);

    // Captions must finish scrolling within the default 7 s: 1.5 s icon + (width + 8) * 120 ms.
    for (int l = FLUID_LEVEL_FULL; l <= FLUID_LEVEL_SENSOR_ERROR; ++l) {
        int width = (int)strlen(fluid_logic_caption(l)) * 6 - 1;
        CHECK(1500 + (width + 8) * 120 <= 7000);
    }

    const fluid_level_t A = FLUID_LEVEL_ABOVE_HALF, B = FLUID_LEVEL_BELOW_HALF;
    const uint32_t hold = fluid_logic_hold_ms(A, B);
    fluid_filter_t f;

    // A real change is accepted once it has held, and reported exactly once.
    fluid_filter_init(&f, A, 0, 0);
    CHECK(!fluid_filter_update(&f, B, 1000));
    CHECK(!fluid_filter_update(&f, B, 1000 + hold - 1));
    CHECK(fluid_filter_update(&f, B, 1000 + hold) && f.stable == B);
    CHECK(!fluid_filter_update(&f, B, 1050 + hold));

    // Slosh: any interruption restarts the hold, so the displayed level never flickers.
    fluid_filter_init(&f, A, 0, 0);
    for (uint32_t t = 50; t < hold * 10; t += 50) {
        CHECK(!fluid_filter_update(&f, (t / 50) % 20 < 12 ? B : A, t));
    }
    CHECK(f.stable == A);

    // Start-up: accepted at once inside the settling window, filtered after it.
    fluid_filter_init(&f, FLUID_LEVEL_EMPTY, 100, 2000);
    CHECK(fluid_filter_update(&f, A, 600) && f.stable == A);
    CHECK(!fluid_filter_update(&f, B, 2200));

    // The 32-bit millisecond clock wraps after 49.7 days of uptime.
    fluid_filter_init(&f, A, 0, 2000);
    CHECK(!fluid_filter_update(&f, A, 5000));
    CHECK(!fluid_filter_update(&f, B, UINT32_MAX - 100));
    CHECK(!fluid_filter_update(&f, B, 500));
    CHECK(fluid_filter_update(&f, B, hold) && f.stable == B);

    printf("%s: %d checks, %d failed\n", failures ? "FAILED" : "PASSED", checks, failures);
    return failures != 0;
}
