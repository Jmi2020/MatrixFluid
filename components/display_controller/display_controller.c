/**
 * @file display_controller.c
 * @brief Display scheduler. One permanent task owns the LED matrix.
 *
 * Every other task only posts commands to a queue, so drawing, switching off and
 * changing settings can never overlap. The auto-off deadline is enforced by that
 * task, and independently by a hardware timer in case the task ever stalls.
 */

#include "display_controller.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "display_ctrl";

#define TASK_STACK_BYTES   4096   // ESP-IDF counts bytes, not words. One log line needs ~1.6 KB.
#define TASK_PRIORITY      4
#define QUEUE_LENGTH       8
#define ICON_HOLD_MS       1500
#define BLINK_MS           300
#define SELF_TEST_MS       700
#define FRAME_MAX_MS       120    // Normal scroll speed
#define FRAME_MIN_MS       45     // Fastest readable scroll speed, used to fit long messages
#define CUTOFF_GRACE_MS    2000   // Hardware cut-off fires this long after the normal deadline
#define CLEAR_RETRY_MS     100
#define DEMO_PAUSE_MS      60000
#define HEARTBEAT_LIMIT_MS 3000

typedef enum { CMD_SHOW_LEVEL, CMD_MESSAGE, CMD_CONFIG_CHANGED } command_type_t;

typedef struct {
    command_type_t type;
    trigger_source_t source;
    uint32_t duration_ms;
    led_color_t color;
    char text[32];
} command_t;

typedef enum { PHASE_IDLE, PHASE_SELF_TEST, PHASE_ICON, PHASE_TEXT } phase_t;

// Shared with other tasks, guarded by s_lock.
static struct {
    display_controller_config_t config;
    display_stats_t stats;
    display_event_callback_t callback;
    void *callback_ctx;
    fluid_level_t shown_level;
    bool active;
    bool demo;
    int64_t next_periodic_ms;
    int64_t heartbeat_ms;
} s_shared;

// Owned by the display task only.
static struct {
    phase_t phase;
    led_pattern_t pattern;
    bool blink;
    bool blink_on;
    led_color_t color;
    char text[32];
    int text_width;
    int offset;
    uint32_t frame_ms;
    int64_t icon_until_ms;
    int64_t next_frame_ms;
    int64_t off_at_ms;
    bool clear_pending;
    size_t demo_scene;
    int64_t demo_next_ms;
    bool message_waiting;
    command_t message;
} s_view;

static SemaphoreHandle_t s_lock;
static QueueHandle_t s_queue;
static TaskHandle_t s_task;
static esp_timer_handle_t s_cutoff_timer;

static const struct {
    led_pattern_t pattern;
    const char *text;
    const led_color_t *color;
} DEMO_SCENES[] = {
    {PATTERN_SELF_TEST, "DEMO", &LED_COLOR_GREEN},
    {PATTERN_GREEN_CHECK, ">50%", &LED_COLOR_GREEN},
    {PATTERN_YELLOW_WARN, "<50%", &LED_COLOR_YELLOW},
    {PATTERN_RED_STOP, "LOW", &LED_COLOR_RED},
};
#define DEMO_SCENE_COUNT (sizeof(DEMO_SCENES) / sizeof(DEMO_SCENES[0]))

static int64_t now_ms(void) {
    return esp_timer_get_time() / 1000;
}

static void lock(void) {
    xSemaphoreTake(s_lock, portMAX_DELAY);
}

static void unlock(void) {
    xSemaphoreGive(s_lock);
}

static display_controller_config_t config_copy(void) {
    lock();
    display_controller_config_t c = s_shared.config;
    unlock();
    return c;
}

static void sanitize(display_controller_config_t *c) {
    if (c->brightness > LED_MAX_BRIGHTNESS) {
        c->brightness = LED_MAX_BRIGHTNESS;
    }
    if (c->periodic_interval_ms < 5000) {
        c->periodic_interval_ms = 5000;
    }
    // The display must always be time-bound: never "no limit".
    if (c->display_duration_ms < 1000) {
        c->display_duration_ms = 1000;
    } else if (c->display_duration_ms > 30000) {
        c->display_duration_ms = 30000;
    }
}

static void level_look(fluid_level_t level, led_pattern_t *pattern, led_color_t *color) {
    switch (level) {
        case FLUID_LEVEL_FULL:
        case FLUID_LEVEL_ABOVE_HALF:
            *pattern = PATTERN_GREEN_CHECK;
            *color = LED_COLOR_GREEN;
            break;
        case FLUID_LEVEL_BELOW_HALF:
            *pattern = PATTERN_YELLOW_WARN;
            *color = LED_COLOR_YELLOW;
            break;
        case FLUID_LEVEL_NEAR_EMPTY:
        case FLUID_LEVEL_EMPTY:
            *pattern = PATTERN_RED_STOP;
            *color = LED_COLOR_RED;
            break;
        default:
            *pattern = PATTERN_ERROR_BLINK;
            *color = LED_COLOR_RED;
            break;
    }
}

// ---------------------------------------------------------------------------
// Display task internals
// ---------------------------------------------------------------------------

/** Runs in the esp_timer task, only if the display task missed its own deadline. */
static void cutoff_callback(void *arg) {
    (void)arg;
    if (led_matrix_is_ready() && led_matrix_clear() != ESP_OK) {
        esp_timer_start_once(s_cutoff_timer, 500 * 1000ULL);  // Keep trying until they are off
    }
    ESP_LOGE(TAG, "Hardware cut-off: display task missed its deadline");
}

static void lights_off(void) {
    s_view.phase = PHASE_IDLE;
    s_view.demo_next_ms = now_ms() + 300;
    // Always send the clear, whatever we believe the state is, and retry until it works.
    s_view.clear_pending = led_matrix_is_ready() && led_matrix_clear() != ESP_OK;
    if (!s_view.clear_pending) {
        esp_timer_stop(s_cutoff_timer);
    }
    lock();
    s_shared.active = s_view.clear_pending;
    unlock();
}

static void set_text(const char *text) {
    size_t i = 0;
    for (; text[i] && i + 1 < sizeof(s_view.text); ++i) {
        char c = text[i];
        s_view.text[i] = (c >= 'a' && c <= 'z') ? (char)(c - 'a' + 'A') : c;
    }
    s_view.text[i] = '\0';
    s_view.text_width = led_matrix_measure_text(s_view.text);
}

/** Switch to scrolling text, choosing a speed that shows all of it before the deadline. */
static void enter_text_phase(int64_t now) {
    s_view.phase = PHASE_TEXT;
    s_view.frame_ms = FRAME_MAX_MS;
    if (s_view.text_width > LED_MATRIX_WIDTH) {
        s_view.offset = LED_MATRIX_WIDTH;
        int64_t fit = (s_view.off_at_ms - now) / (s_view.text_width + LED_MATRIX_WIDTH);
        if (fit < FRAME_MIN_MS) {
            fit = FRAME_MIN_MS;
        }
        if (fit < s_view.frame_ms) {
            s_view.frame_ms = (uint32_t)fit;
        }
    } else {
        s_view.offset = (LED_MATRIX_WIDTH - s_view.text_width) / 2;
    }
    s_view.next_frame_ms = now;
}

static void begin_show(int64_t now, uint32_t duration_ms) {
    s_view.off_at_ms = now + duration_ms;
    esp_timer_stop(s_cutoff_timer);  // Restarting an armed timer fails, so stop it first
    esp_err_t err = esp_timer_start_once(s_cutoff_timer, (uint64_t)(duration_ms + CUTOFF_GRACE_MS) * 1000ULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Cut-off timer not armed: %s", esp_err_to_name(err));
    }
    lock();
    s_shared.active = true;
    unlock();
}

static void begin_icon(int64_t now, led_pattern_t pattern, const char *text, led_color_t color,
                       uint32_t duration_ms, uint8_t brightness) {
    s_view.pattern = pattern;
    s_view.color = color;
    s_view.blink = (pattern == PATTERN_ERROR_BLINK);
    s_view.blink_on = true;
    set_text(text);
    s_view.phase = PHASE_ICON;
    uint32_t hold = duration_ms / 3 < ICON_HOLD_MS ? duration_ms / 3 : ICON_HOLD_MS;
    s_view.icon_until_ms = now + hold;
    s_view.next_frame_ms = s_view.blink ? now + BLINK_MS : s_view.icon_until_ms;
    led_matrix_show_pattern(pattern, brightness);
}

static void count_display(trigger_source_t source, fluid_level_t level, int64_t now) {
    lock();
    s_shared.stats.total_displays++;
    s_shared.stats.last_display_time = (uint32_t)now;
    s_shared.stats.last_trigger = source;
    switch (source) {
        case TRIGGER_SOURCE_MANUAL:       s_shared.stats.manual_triggers++; break;
        case TRIGGER_SOURCE_PERIODIC:     s_shared.stats.periodic_triggers++; break;
        case TRIGGER_SOURCE_FLUID_CHANGE: s_shared.stats.fluid_change_triggers++; break;
        default: break;
    }
    if (source != TRIGGER_SOURCE_SYSTEM) {
        s_shared.shown_level = level;
    }
    display_event_callback_t cb = s_shared.callback;
    void *ctx = s_shared.callback_ctx;
    unlock();
    if (cb) {
        cb(source, level, ctx);
    }
}

static void show_level(trigger_source_t source) {
    const display_controller_config_t cfg = config_copy();
    const fluid_level_t level = fluid_sensors_get_level();
    const int64_t now = now_ms();
    led_pattern_t pattern;
    led_color_t color;
    level_look(level, &pattern, &color);

    begin_show(now, cfg.display_duration_ms);
    begin_icon(now, pattern, fluid_logic_caption(level), color, cfg.display_duration_ms, cfg.brightness);
    count_display(source, level, now);
}

static void show_message(const command_t *cmd) {
    const display_controller_config_t cfg = config_copy();
    const int64_t now = now_ms();
    uint32_t duration = cfg.display_duration_ms;
    if (cmd->duration_ms && cmd->duration_ms < duration) {
        duration = cmd->duration_ms;  // A message may be shorter than the configured limit, never longer
    }
    s_view.color = cmd->color;
    set_text(cmd->text);
    begin_show(now, duration);
    enter_text_phase(now);
    count_display(TRIGGER_SOURCE_SYSTEM, fluid_sensors_get_level(), now);
}

static void draw_next_frame(int64_t now) {
    const uint8_t brightness = config_copy().brightness;

    switch (s_view.phase) {
        case PHASE_SELF_TEST:
            show_level(TRIGGER_SOURCE_STARTUP);
            break;

        case PHASE_ICON:
            if (now >= s_view.icon_until_ms) {
                enter_text_phase(now);
                break;
            }
            s_view.blink_on = !s_view.blink_on;
            led_matrix_show_pattern(s_view.blink_on ? s_view.pattern : PATTERN_OFF, brightness);
            s_view.next_frame_ms = now + BLINK_MS;
            break;

        case PHASE_TEXT:
            led_matrix_draw_text_frame(s_view.text, (int16_t)s_view.offset, s_view.color, brightness);
            if (s_view.text_width > LED_MATRIX_WIDTH && --s_view.offset < -s_view.text_width) {
                s_view.offset = LED_MATRIX_WIDTH;
            }
            s_view.next_frame_ms = now + s_view.frame_ms;
            break;

        case PHASE_IDLE:
            break;
    }
}

static void schedule_periodic(int64_t from) {
    lock();
    const bool on = s_shared.config.mode == DISPLAY_MODE_PERIODIC;
    s_shared.next_periodic_ms = on ? from + s_shared.config.periodic_interval_ms : 0;
    unlock();
}

static void handle_command(const command_t *cmd) {
    switch (cmd->type) {
        case CMD_SHOW_LEVEL:
            show_level(cmd->source);
            break;
        case CMD_MESSAGE:
            if (s_view.phase == PHASE_IDLE) {
                show_message(cmd);
            } else {
                s_view.message = *cmd;  // Shown once the current display has finished
                s_view.message_waiting = true;
            }
            break;
        case CMD_CONFIG_CHANGED:
            schedule_periodic(now_ms());
            s_view.demo_scene = 0;
            s_view.demo_next_ms = now_ms();
            break;
    }
}

static void run_idle_schedule(int64_t now) {
    if (s_view.message_waiting) {
        s_view.message_waiting = false;
        show_message(&s_view.message);
        return;
    }
    lock();
    const bool demo = s_shared.demo;
    const int64_t due = s_shared.next_periodic_ms;
    unlock();

    if (due && now >= due) {
        schedule_periodic(now);
        if (!demo) {
            show_level(TRIGGER_SOURCE_PERIODIC);
            return;
        }
    }
    if (demo && now >= s_view.demo_next_ms) {
        if (s_view.demo_scene >= DEMO_SCENE_COUNT) {
            s_view.demo_scene = 0;
            s_view.demo_next_ms = now + DEMO_PAUSE_MS;
            return;
        }
        const display_controller_config_t cfg = config_copy();
        const size_t i = s_view.demo_scene++;
        begin_show(now, cfg.display_duration_ms);
        begin_icon(now, DEMO_SCENES[i].pattern, DEMO_SCENES[i].text, *DEMO_SCENES[i].color,
                   cfg.display_duration_ms, cfg.brightness);
        count_display(TRIGGER_SOURCE_DEMO, fluid_sensors_get_level(), now);
    }
}

static TickType_t ticks_until_next_event(void) {
    if (s_view.clear_pending) {
        return pdMS_TO_TICKS(CLEAR_RETRY_MS);
    }
    int64_t wait = 250;  // Idle: notice schedule changes promptly and keep feeding the watchdog
    if (s_view.phase != PHASE_IDLE) {
        const int64_t now = now_ms();
        const int64_t next = s_view.next_frame_ms < s_view.off_at_ms ? s_view.next_frame_ms : s_view.off_at_ms;
        wait = next - now;
        if (wait < 0) {
            wait = 0;
        } else if (wait > 1000) {
            wait = 1000;
        }
    }
    const TickType_t ticks = pdMS_TO_TICKS((uint32_t)wait);
    return ticks ? ticks : 1;
}

static void display_task(void *arg) {
    (void)arg;
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_task_wdt_add(NULL));

    // Brief lamp test, then straight to the real level.
    const display_controller_config_t cfg = config_copy();
    schedule_periodic(now_ms());
    begin_show(now_ms(), cfg.display_duration_ms);
    s_view.phase = PHASE_SELF_TEST;
    s_view.next_frame_ms = now_ms() + SELF_TEST_MS;
    led_matrix_show_pattern(PATTERN_SELF_TEST, cfg.brightness);

    while (1) {
        command_t cmd;
        if (xQueueReceive(s_queue, &cmd, ticks_until_next_event()) == pdTRUE) {
            handle_command(&cmd);
        }

        const int64_t now = now_ms();
        if (s_view.clear_pending) {
            lights_off();
        } else if (s_view.phase == PHASE_IDLE) {
            run_idle_schedule(now);
        } else if (now >= s_view.off_at_ms) {
            lights_off();
        } else if (now >= s_view.next_frame_ms) {
            draw_next_frame(now);
        }

        lock();
        s_shared.heartbeat_ms = now;
        unlock();
        esp_task_wdt_reset();
    }
}

static esp_err_t post(const command_t *cmd) {
    if (!s_task) {
        return ESP_ERR_INVALID_STATE;
    }
    return xQueueSend(s_queue, cmd, pdMS_TO_TICKS(200)) == pdTRUE ? ESP_OK : ESP_ERR_TIMEOUT;
}

// ---------------------------------------------------------------------------
// Public API (callable from any task)
// ---------------------------------------------------------------------------

esp_err_t display_controller_init(const display_controller_config_t *config) {
    if (!config) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_lock) {
        return ESP_OK;
    }

    s_shared.config = *config;
    sanitize(&s_shared.config);
    s_shared.shown_level = FLUID_LEVEL_SENSOR_ERROR;

    const esp_timer_create_args_t cutoff_args = {.callback = cutoff_callback, .name = "led_cutoff"};
    esp_err_t err = esp_timer_create(&cutoff_args, &s_cutoff_timer);
    if (err != ESP_OK) {
        return err;
    }
    s_queue = xQueueCreate(QUEUE_LENGTH, sizeof(command_t));
    SemaphoreHandle_t mutex = xSemaphoreCreateMutex();
    if (!s_queue || !mutex) {
        return ESP_ERR_NO_MEM;
    }
    s_lock = mutex;
    return ESP_OK;
}

esp_err_t display_controller_start(void) {
    if (!s_lock) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_task) {
        return ESP_OK;
    }
    if (xTaskCreate(display_task, "display", TASK_STACK_BYTES, NULL, TASK_PRIORITY, &s_task) != pdPASS) {
        s_task = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t display_controller_trigger_manual(void) {
    const command_t cmd = {.type = CMD_SHOW_LEVEL, .source = TRIGGER_SOURCE_MANUAL};
    return post(&cmd);
}

esp_err_t display_controller_show_message(const char *text, led_color_t color, uint32_t duration_ms) {
    if (!text || !text[0]) {
        return ESP_ERR_INVALID_ARG;
    }
    command_t cmd = {.type = CMD_MESSAGE, .color = color, .duration_ms = duration_ms};
    strlcpy(cmd.text, text, sizeof(cmd.text));
    return post(&cmd);
}

esp_err_t display_controller_set_config(const display_controller_config_t *config) {
    if (!config || !s_lock) {
        return config ? ESP_ERR_INVALID_STATE : ESP_ERR_INVALID_ARG;
    }
    display_controller_config_t clean = *config;
    sanitize(&clean);
    lock();
    s_shared.config = clean;
    unlock();
    if (!s_task) {
        return ESP_OK;  // Picked up when the task starts
    }
    const command_t cmd = {.type = CMD_CONFIG_CHANGED};
    return post(&cmd);
}

esp_err_t display_controller_get_config(display_controller_config_t *config) {
    if (!config || !s_lock) {
        return config ? ESP_ERR_INVALID_STATE : ESP_ERR_INVALID_ARG;
    }
    *config = config_copy();
    return ESP_OK;
}

esp_err_t display_controller_set_demo(bool enabled) {
    if (!s_lock) {
        return ESP_ERR_INVALID_STATE;
    }
    lock();
    s_shared.demo = enabled;
    unlock();
    if (!s_task) {
        return ESP_OK;
    }
    const command_t cmd = {.type = CMD_CONFIG_CHANGED};
    return post(&cmd);
}

bool display_controller_demo_enabled(void) {
    if (!s_lock) {
        return false;
    }
    lock();
    const bool demo = s_shared.demo;
    unlock();
    return demo;
}

esp_err_t display_controller_update_fluid_level(fluid_level_t new_level, fluid_level_t old_level) {
    // Levels are ordered best to worst, so "greater" means the tank dropped or a sensor failed.
    if (new_level <= old_level) {
        return ESP_OK;
    }
    const command_t cmd = {.type = CMD_SHOW_LEVEL, .source = TRIGGER_SOURCE_FLUID_CHANGE};
    return post(&cmd);
}

esp_err_t display_controller_register_callback(display_event_callback_t callback, void *user_ctx) {
    if (!s_lock) {
        return ESP_ERR_INVALID_STATE;
    }
    lock();
    s_shared.callback = callback;
    s_shared.callback_ctx = user_ctx;
    unlock();
    return ESP_OK;
}

esp_err_t display_controller_get_stats(display_stats_t *stats) {
    if (!stats || !s_lock) {
        return stats ? ESP_ERR_INVALID_STATE : ESP_ERR_INVALID_ARG;
    }
    lock();
    *stats = s_shared.stats;
    unlock();
    return ESP_OK;
}

bool display_controller_is_active(void) {
    if (!s_lock) {
        return false;
    }
    lock();
    const bool active = s_shared.active;
    unlock();
    return active;
}

fluid_level_t display_controller_get_current_level(void) {
    if (!s_lock) {
        return FLUID_LEVEL_SENSOR_ERROR;
    }
    lock();
    const fluid_level_t level = s_shared.shown_level;
    unlock();
    return level;
}

uint32_t display_controller_seconds_to_next(void) {
    if (!s_lock) {
        return 0;
    }
    lock();
    const int64_t due = s_shared.next_periodic_ms;
    unlock();
    const int64_t left = due - now_ms();
    return (due && left > 0) ? (uint32_t)((left + 999) / 1000) : 0;
}

bool display_controller_is_healthy(void) {
    if (!s_task) {
        return false;
    }
    lock();
    const int64_t beat = s_shared.heartbeat_ms;
    unlock();
    return beat && now_ms() - beat < HEARTBEAT_LIMIT_MS;
}

const char *display_controller_mode_to_string(display_mode_t mode) {
    switch (mode) {
        case DISPLAY_MODE_MANUAL_ONLY: return "MANUAL_ONLY";
        case DISPLAY_MODE_PERIODIC:    return "PERIODIC";
        default:                       return "UNKNOWN";
    }
}

const char *display_controller_trigger_to_string(trigger_source_t source) {
    switch (source) {
        case TRIGGER_SOURCE_MANUAL:       return "MANUAL";
        case TRIGGER_SOURCE_PERIODIC:     return "PERIODIC";
        case TRIGGER_SOURCE_FLUID_CHANGE: return "FLUID_CHANGE";
        case TRIGGER_SOURCE_STARTUP:      return "STARTUP";
        case TRIGGER_SOURCE_SYSTEM:       return "SYSTEM";
        case TRIGGER_SOURCE_DEMO:         return "DEMO";
        default:                          return "UNKNOWN";
    }
}
