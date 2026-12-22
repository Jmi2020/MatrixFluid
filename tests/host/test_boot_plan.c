#include "boot_plan.h"
#include <stdio.h>
#include <string.h>

static int failures, checks;
#define CHECK(c) do { ++checks; if (!(c)) { ++failures; printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)

// The order main.c uses in safe and last-resort mode: the LEDs first, because only they touch a safety rule
static const boot_step_t ORDER[] = {BOOT_STEP_LEDS, BOOT_STEP_LOGS, BOOT_STEP_CRASH_RECORD};
#define NSTEPS 3

static boot_record_t after_crashes(uint32_t n) {
    boot_record_t r;
    memset(&r, 0xA5, sizeof(r));  // Whatever was there before power-on
    boot_restarted(&r, RESTART_OTHER);
    for (uint32_t i = 0; i < n; ++i) boot_restarted(&r, RESTART_CRASH);
    return r;
}

/** Start every step in order without crashing; returns the steps that ran. */
static uint32_t start_all(boot_record_t *r) {
    uint32_t ran = 0;
    for (int i = 0; i < NSTEPS; ++i) {
        if (boot_step_begin(r, ORDER[i])) {
            ran |= ORDER[i];
            boot_step_end(r);
        }
    }
    return ran;
}

/** Crash while `step` is starting, after the steps before it ran. */
static void crash_during(boot_record_t *r, boot_step_t step) {
    for (int i = 0; i < NSTEPS; ++i) {
        if (boot_step_begin(r, ORDER[i])) {
            if (ORDER[i] == step) break;
            boot_step_end(r);
        }
    }
    boot_restarted(r, RESTART_CRASH);
}

static void test_modes(void) {
    for (uint32_t n = 0; n < 4; ++n) { boot_record_t r = after_crashes(n); CHECK(boot_mode(&r) == BOOT_NORMAL); }
    for (uint32_t n = 4; n < 6; ++n) { boot_record_t r = after_crashes(n); CHECK(boot_mode(&r) == BOOT_SAFE); }
    for (uint32_t n = 6; n < 40; ++n) { boot_record_t r = after_crashes(n); CHECK(boot_mode(&r) == BOOT_LAST_RESORT); }

    boot_record_t r = after_crashes(5);
    boot_restarted(&r, RESTART_POWER_DIP);  // Says nothing about the software
    CHECK(r.crashes == 5 && boot_mode(&r) == BOOT_SAFE);
    boot_restarted(&r, RESTART_OTHER);
    CHECK(r.crashes == 0 && boot_mode(&r) == BOOT_NORMAL);

    r = after_crashes(7);
    boot_stable(&r);
    CHECK(r.crashes == 0 && r.blamed == 0 && r.tried == 0 && r.running == 0);

    r.crashes = UINT32_MAX;  // Never wraps back to normal mode
    boot_restarted(&r, RESTART_CRASH);
    CHECK(r.crashes == UINT32_MAX && boot_mode(&r) == BOOT_LAST_RESORT);
}

static void test_same_as_before_without_blame(void) {
    // Counts 0 to 5 start what v1.0.0 started, as long as no step crashed while starting
    for (uint32_t n = 0; n < 6; ++n) {
        boot_record_t r = after_crashes(n);
        CHECK(start_all(&r) == BOOT_STEPS_ALL);
        CHECK(start_all(&r) == BOOT_STEPS_ALL);  // Normal and safe mode do not count attempts
        CHECK(r.tried == 0 && r.blamed == 0 && r.running == 0);
    }
}

static void test_blame(void) {
    // A crash while the LEDs start: safe mode leaves them out, but starts the rest
    boot_record_t r = after_crashes(4);
    crash_during(&r, BOOT_STEP_LEDS);
    CHECK(r.blamed == BOOT_STEP_LEDS && r.running == 0 && r.crashes == 5);
    CHECK(start_all(&r) == (BOOT_STEP_LOGS | BOOT_STEP_CRASH_RECORD));

    // Normal mode still starts a blamed step: it needs the LEDs, and safe mode follows soon enough
    r = after_crashes(1);
    crash_during(&r, BOOT_STEP_LEDS);
    CHECK(boot_mode(&r) == BOOT_NORMAL && start_all(&r) == BOOT_STEPS_ALL);
    boot_restarted(&r, RESTART_CRASH);
    boot_restarted(&r, RESTART_CRASH);
    CHECK(boot_mode(&r) == BOOT_SAFE && start_all(&r) == (BOOT_STEP_LOGS | BOOT_STEP_CRASH_RECORD));

    // A crash after a step finished, or a power dip during one, blames nothing
    r = after_crashes(4);
    start_all(&r);
    boot_restarted(&r, RESTART_CRASH);
    CHECK(r.blamed == 0);
    CHECK(boot_step_begin(&r, BOOT_STEP_LOGS));
    boot_restarted(&r, RESTART_POWER_DIP);
    CHECK(r.blamed == 0 && r.running == 0);

    // Blame accumulates for the series and ends with it
    r = after_crashes(4);
    crash_during(&r, BOOT_STEP_LEDS);
    crash_during(&r, BOOT_STEP_CRASH_RECORD);
    CHECK(r.blamed == (BOOT_STEP_LEDS | BOOT_STEP_CRASH_RECORD));
    CHECK(start_all(&r) == BOOT_STEP_LOGS);
    boot_restarted(&r, RESTART_OTHER);
    CHECK(r.blamed == 0 && start_all(&r) == BOOT_STEPS_ALL);

    // Only known steps can be blamed
    r = after_crashes(4);
    r.running = 0xFFFFFFF0u | BOOT_STEP_LOGS;
    boot_restarted(&r, RESTART_CRASH);
    CHECK(r.blamed == BOOT_STEP_LOGS);
}

static void test_last_resort(void) {
    // The LEDs are still switched off in last-resort mode, unless that is what crashed
    boot_record_t r = after_crashes(6);
    CHECK(boot_step_begin(&r, BOOT_STEP_LEDS));
    boot_step_end(&r);

    // Each step at most once in this mode
    r = after_crashes(6);
    CHECK(start_all(&r) == BOOT_STEPS_ALL);
    CHECK(r.tried == BOOT_STEPS_ALL);
    boot_restarted(&r, RESTART_CRASH);
    CHECK(start_all(&r) == 0);

    // Steps never reached in the last attempt still get their one try
    r = after_crashes(6);
    crash_during(&r, BOOT_STEP_LEDS);
    CHECK(r.blamed == BOOT_STEP_LEDS);
    CHECK(start_all(&r) == (BOOT_STEP_LOGS | BOOT_STEP_CRASH_RECORD));

    // Blamed in safe mode: never tried in last-resort mode
    r = after_crashes(5);
    crash_during(&r, BOOT_STEP_LEDS);
    CHECK(boot_mode(&r) == BOOT_LAST_RESORT && !boot_step_begin(&r, BOOT_STEP_LEDS));
}

// Every possible crash sequence from power-on: where each boot crashes is chosen in every way.
static int worst_boot;
static void explore(boot_record_t r, int boot) {
    boot_record_t plan = r;  // What this boot would start if nothing crashed
    const uint32_t wants = start_all(&plan);
    if (wants && boot > worst_boot) worst_boot = boot;
    if (boot >= 16) {
        CHECK(wants == 0);
        return;
    }
    const boot_mode_t mode = boot_mode(&r);
    const int planned = __builtin_popcount(wants);
    for (int crash_at = 0; crash_at <= planned; ++crash_at) {  // While the n-th planned step starts, or after all
        boot_record_t x = r;
        const uint32_t blamed = x.blamed, tried = x.tried;
        int started = 0;
        for (int i = 0; i < NSTEPS; ++i) {
            if (!boot_step_begin(&x, ORDER[i])) continue;
            if (mode != BOOT_NORMAL) CHECK(!(blamed & ORDER[i]));       // A blamed step never runs again
            if (mode == BOOT_LAST_RESORT) CHECK(!(tried & ORDER[i]));   // At most once in last-resort mode
            if (started++ == crash_at) break;
            boot_step_end(&x);
        }
        boot_restarted(&x, RESTART_CRASH);
        explore(x, boot + 1);
    }
}

static void test_always_settles(void) {
    explore(after_crashes(0), 1);
    // Boots 1-4 normal, 5-6 safe, then at most one last-resort boot per step still starts anything
    CHECK(worst_boot == 6 + NSTEPS);
}

static void test_names(void) {
    CHECK(strcmp(boot_step_name(BOOT_STEP_LEDS), "LEDs") == 0);
    CHECK(strcmp(boot_step_name(BOOT_STEP_LOGS), "log") == 0);
    CHECK(strcmp(boot_step_name(BOOT_STEP_CRASH_RECORD), "crash record") == 0);
    CHECK(strcmp(boot_step_name((boot_step_t)0), "?") == 0);
}

int main(void) {
    test_modes();
    test_same_as_before_without_blame();
    test_blame();
    test_last_resort();
    test_always_settles();
    test_names();
    printf("%s: %d checks, %d failed\n", failures ? "FAILED" : "PASSED", checks, failures);
    return failures != 0;
}
