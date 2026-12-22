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

    memset(&r, 0xA5, sizeof(r));  // Cleared directly, then a crash: nothing left over
    boot_stable(&r);
    boot_restarted(&r, RESTART_CRASH);
    CHECK(r.crashes == 1 && r.blamed == 0 && r.tried == 0 && r.running == 0);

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

static void test_usable(void) {
    boot_record_t r = {0};
    CHECK(boot_record_usable(&r));
    r = after_crashes(6);
    start_all(&r);
    CHECK(boot_record_usable(&r));
    r = after_crashes(4);
    crash_during(&r, BOOT_STEP_LEDS);
    CHECK(boot_record_usable(&r));
    boot_record_t x = r;
    CHECK(boot_step_begin(&x, BOOT_STEP_LOGS) && boot_record_usable(&x));  // While a step starts

    // v1.0.0 keeps its magic number where `running` is now: a rollback to it and back leaves it there
    x = r; x.running = 0x4D464331; CHECK(!boot_record_usable(&x));
    x = r; x.running = BOOT_STEP_LEDS | BOOT_STEP_LOGS; CHECK(!boot_record_usable(&x));  // One step at a time
    x = r; x.blamed = 1u << 3; CHECK(!boot_record_usable(&x));
    x = r; x.tried = 0x80000000u; CHECK(!boot_record_usable(&x));
    x = r; x.crashes = 0xA5A5A5A5u; CHECK(boot_record_usable(&x));  // Any count is possible; it saturates
}

// Every sequence from power-on: each start crashes or loses power before, during or after any step.
// States are (crashes, blamed, tried); `running` is always 0 when a start begins. A start that crashes
// before its first optional step (in Wi-Fi, say) cannot be helped by these rules, as in v1.0.0.
#define MAX_CRASHES 16
static bool seen[MAX_CRASHES][BOOT_STEPS_ALL + 1][BOOT_STEPS_ALL + 1];
static int states;
static void explore(boot_record_t r) {
    CHECK(boot_record_usable(&r));
    if (!boot_record_usable(&r) || r.crashes >= MAX_CRASHES || seen[r.crashes][r.blamed][r.tried]) return;
    seen[r.crashes][r.blamed][r.tried] = true;
    ++states;
    boot_record_t plan = r;  // What this start would run if nothing went wrong
    const uint32_t wants = start_all(&plan);
    const boot_mode_t mode = boot_mode(&r);
    CHECK(wants == (mode == BOOT_NORMAL ? BOOT_STEPS_ALL
                    : mode == BOOT_SAFE ? BOOT_STEPS_ALL & ~r.blamed
                                        : BOOT_STEPS_ALL & ~(r.blamed | r.tried)));
    const int planned = __builtin_popcount(wants);
    // Where it stops: 0 before the first step, 2k-1 while the k-th planned step starts, 2k just after it
    for (int at = 0; at <= 2 * planned; ++at) {
        for (int dip = 0; dip < 2; ++dip) {
            boot_record_t x = r;
            int started = 0;
            uint32_t starting = 0;
            for (int i = 0; i < NSTEPS && at > 0; ++i) {
                if (!boot_step_begin(&x, ORDER[i])) continue;
                if (mode != BOOT_NORMAL) CHECK(!(r.blamed & ORDER[i]));      // A blamed step never runs again
                if (mode == BOOT_LAST_RESORT) CHECK(!(r.tried & ORDER[i]));  // At most once in last-resort mode
                if (at == 2 * ++started - 1) { starting = ORDER[i]; break; }
                boot_step_end(&x);
                if (at == 2 * started) break;
            }
            CHECK(boot_record_usable(&x));  // crash_info.c checks the record before boot_restarted()
            boot_restarted(&x, dip ? RESTART_POWER_DIP : RESTART_CRASH);
            if (dip) {
                CHECK(x.crashes == r.crashes && x.blamed == r.blamed);  // A power dip blames nothing
            } else {
                CHECK(x.crashes == r.crashes + 1);                      // The series never starts over by itself
                CHECK(x.blamed == (r.blamed | starting));               // Exactly the step that was starting
            }
            CHECK((x.tried & r.tried) == r.tried);  // A step's one try is never given back within the series
            // In last-resort mode every start that runs a step uses up that step's one try, so at most
            // NSTEPS such starts happen before nothing optional runs at all
            if (mode == BOOT_LAST_RESORT && started) CHECK(__builtin_popcount(x.tried) > __builtin_popcount(r.tried));
            explore(x);
        }
    }
}

static void test_always_settles(void) {
    explore(after_crashes(0));
    CHECK(states > 100);
    for (uint32_t c = 6; c < MAX_CRASHES; ++c) {  // Once every step is used up or blamed, nothing runs
        boot_record_t r = {.crashes = c, .tried = BOOT_STEP_LOGS | BOOT_STEP_CRASH_RECORD, .blamed = BOOT_STEP_LEDS};
        CHECK(start_all(&r) == 0);
    }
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
    test_usable();
    test_always_settles();
    test_names();
    printf("%s: %d checks, %d failed\n", failures ? "FAILED" : "PASSED", checks, failures);
    return failures != 0;
}
