#include "alert_logic.h"
#include <stdio.h>

static int failures, checks;
#define CHECK(c) do { ++checks; if (!(c)) { ++failures; printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)
#define LOW  FLUID_LEVEL_EMPTY
#define OK_  FLUID_LEVEL_ABOVE_HALF
#define T0   1800000000LL

static alert_input_t in(fluid_level_t level, uint32_t up, bool online) {
    return (alert_input_t){.level = level, .uptime_s = up, .epoch = T0 + up, .online = online, .online_for_s = online ? 100 : 0};
}
// Runs one step the way the task does and counts deliveries.
static int step(alert_state_t *s, alert_input_t i, bool works) {
    if (alert_logic_step(s, &i) != ALERT_SEND) return 0;
    alert_logic_result(s, &i, works);
    return 1;
}

int main(void) {
    // Low at home: exactly one alert, however long it stays low that day.
    alert_state_t s = {0};
    int sent = 0;
    for (uint32_t t = 10; t < 86000; t += 30) sent += step(&s, in(LOW, t, true), true);
    CHECK(sent == 1);
    // One reminder per day after that.
    for (uint32_t t = 86000; t < 86400 * 3; t += 30) sent += step(&s, in(LOW, t, true), true);
    CHECK(sent == 3);

    // Goes low away from home: waits, then sends when home Wi-Fi is back.
    s = (alert_state_t){0}; sent = 0;
    for (uint32_t t = 10; t < 4000; t += 30) sent += step(&s, in(LOW, t, false), true);
    CHECK(sent == 0);
    CHECK(step(&s, in(LOW, 4000, true), true) == 1);

    // Ignition off and on ten times in a day while low: the saved state prevents repeats.
    for (int drive = 1; drive <= 10; ++drive) {
        alert_state_t restarted = {.saved = s.saved};
        alert_input_t i = in(LOW, 20, true);
        i.epoch = T0 + 4000 + drive * 7200;
        CHECK(alert_logic_step(&restarted, &i) == ALERT_NOTHING);
    }

    // Sloshing around the reserve sensor for an hour does not alert again.
    sent = 0;
    for (uint32_t t = 5000; t < 8600; t += 30) sent += step(&s, in((t / 30) % 4 ? LOW : OK_, t, true), true);
    CHECK(sent == 0);

    // A real refill re-arms it, and the next drop alerts at once.
    alert_input_t r = in(OK_, 10000, true);
    CHECK(alert_logic_step(&s, &r) == ALERT_NOTHING);
    r = in(OK_, 10000 + ALERT_REARM_S, true);
    CHECK(alert_logic_step(&s, &r) == ALERT_SAVE && !s.saved.sent);
    CHECK(step(&s, in(LOW, 11000, true), true) == 1);

    // Refill followed by a short drive never re-arms, but the next day's drop still alerts.
    s = (alert_state_t){.saved = {.sent = true, .sent_epoch = T0}};
    alert_input_t later = in(LOW, 20, true); later.epoch = T0 + 20 * 86400;
    CHECK(alert_logic_step(&s, &later) == ALERT_SEND);

    // A failing webhook is retried with growing pauses, not hammered.
    s = (alert_state_t){0}; sent = 0;
    for (uint32_t t = 10; t < 10 + 4 * 3600; t += 10) sent += step(&s, in(LOW, t, true), false);
    CHECK(sent >= 5 && sent <= 8);
    CHECK(!s.saved.sent);

    // A sensor fault neither alerts nor counts as a refill.
    s = (alert_state_t){.saved = {.sent = true, .sent_epoch = T0}};
    for (uint32_t t = 10; t < 5000; t += 30) { alert_input_t e = in(FLUID_LEVEL_SENSOR_ERROR, t, true); CHECK(alert_logic_step(&s, &e) == ALERT_NOTHING); }
    CHECK(s.saved.sent);

    // Clock not set: wait briefly for it, then send anyway, and start the day once it is known.
    s = (alert_state_t){0};
    alert_input_t n = in(LOW, 20, true); n.epoch = 0; n.online_for_s = 5;
    CHECK(alert_logic_step(&s, &n) == ALERT_NOTHING);
    n.online_for_s = ALERT_CLOCK_WAIT_S;
    CHECK(alert_logic_step(&s, &n) == ALERT_SEND);
    alert_logic_result(&s, &n, true);
    CHECK(alert_logic_step(&s, &n) == ALERT_NOTHING);
    n = in(LOW, 60, true);
    CHECK(alert_logic_step(&s, &n) == ALERT_SAVE && s.saved.sent_epoch == T0 + 60);

    printf("%s: %d checks, %d failed\n", failures ? "FAILED" : "PASSED", checks, failures);
    return failures != 0;
}
