/**
 * @file main.c
 * @brief MatrixFluid: vehicle fluid level indicator
 *
 * Start-up order matters. The device is sealed in a case, so the rollback gate, the portal and
 * firmware updates start first and must not depend on the LEDs, the sensors or home Wi-Fi.
 */

#include <stdio.h>

#include "alerts.h"
#include "display_controller.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "fluid_sensors.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "led_matrix.h"
#include "ota_update.h"
#include "portal.h"
#include "settings.h"
#include "wifi_net.h"

static const char *TAG = "matrixfluid";

#define CONFIRM_TIMEOUT_S      120  // A new image must have been healthy for a minute by then
#define STATUS_LOG_INTERVAL_S  60
#define STABLE_AFTER_S         300  // Running this long ends a series of crashes
#define UNREACHABLE_RESTART_S  300  // Restart if our own network or portal stays down this long

/** Everything needed to update this device again. Home Wi-Fi is deliberately not included. */
static bool can_be_updated(void) {
    const bool portal_ok = portal_is_healthy();
    return wifi_net_ap_running() && portal_ok;
}

static bool firmware_is_healthy(void) {
    const bool reachable = can_be_updated();
    return reachable && fluid_sensors_is_healthy() && display_controller_is_healthy();
}

static void on_level_changed(fluid_level_t new_level, fluid_level_t old_level, void *ctx) {
    (void)ctx;
    ESP_LOGI(TAG, "Level: %s -> %s", fluid_level_to_string(old_level), fluid_level_to_string(new_level));
    display_controller_update_fluid_level(new_level, old_level);
}

static void on_home_ip(const char *ip) {
    char text[24];
    snprintf(text, sizeof(text), "IP %s", ip);
    display_controller_show_message(text, LED_COLOR_GREEN, 0);
}

static bool is_home_online(void) {
    wifi_net_status_t status;
    wifi_net_get_status(&status);
    return status.connected;
}

static void leds_off_before_restart(void) {
    if (led_matrix_is_ready()) {
        led_matrix_clear();
    }
}

/** Report a start-up step and show the watchdog that start-up is still moving. */
static void done(const char *what, esp_err_t err) {
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "%s failed: %s. Continuing without it", what, esp_err_to_name(err));
    }
    esp_task_wdt_reset();
}

static void start_leds(void) {
    const led_config_t led_config = {.brightness = 0};
    done("LED matrix", led_matrix_init(&led_config));
    esp_register_shutdown_handler(leds_off_before_restart);
}

/** Run an optional start-up step, unless it crashed or hung the device before (see boot_plan.h). */
static void optional_step(boot_step_t step, void (*start)(void)) {
    if (crash_info_step_begin(step)) {
        start();
        crash_info_step_end();
    }
    esp_task_wdt_reset();
}

static void start_diagnostics(void) {
    optional_step(BOOT_STEP_LOGS, portal_logs_init);
    crash_info_init();
    optional_step(BOOT_STEP_CRASH_RECORD, crash_info_read_record);
}

static void start_indicator(void) {
    settings_t settings;
    settings_get(&settings);
    const display_controller_config_t display_config = portal_display_config(&settings);
    done("Sensors", fluid_sensors_init(NULL));
    done("Display setup", display_controller_init(&display_config));
    display_controller_set_demo(settings.demo_enabled);
    fluid_sensors_register_callback(on_level_changed, NULL);
    done("Display", display_controller_start());
    done("Alerts", alerts_init(is_home_online));
}

void app_main(void) {
    // First of all, so that a new image that blocks or crashes anywhere below is undone.
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_task_wdt_add(NULL));
    done("Update check", ota_update_start_gate(firmware_is_healthy, CONFIRM_TIMEOUT_S));

    // Counted before anything else can crash. In safe mode everything optional waits for the portal.
    const boot_mode_t mode = crash_info_count_restart();
    if (mode == BOOT_NORMAL) {
        optional_step(BOOT_STEP_LEDS, start_leds);
    } else {
        ESP_LOGE(TAG, "%s: starting our own network and updates first",
                 mode == BOOT_SAFE ? "Crashed repeatedly, safe mode" : "Safe mode crashed too, last-resort mode");
    }
    done("Settings", settings_init());
    if (mode == BOOT_NORMAL) {
        start_diagnostics();
    }

    // The way back in.
    done("Wi-Fi", wifi_net_start(on_home_ip, mode == BOOT_NORMAL));
    done("Portal", portal_start());

    if (mode == BOOT_NORMAL) {
        start_indicator();
    } else {
        optional_step(BOOT_STEP_LEDS, start_leds);  // Only to switch them off. First: the display must not stay lit
        start_diagnostics();
    }

    unsigned unreachable_s = 0;
    for (unsigned s = 0;; ++s) {
        esp_task_wdt_reset();
        unreachable_s = (can_be_updated() || ota_update_busy()) ? 0 : unreachable_s + 1;
        if (unreachable_s >= UNREACHABLE_RESTART_S) {
            ESP_LOGE(TAG, "Portal unreachable for %u s, restarting", unreachable_s);
            esp_restart();
        }
        if (s == STABLE_AFTER_S && mode == BOOT_NORMAL) {
            crash_info_mark_stable();
        }
        if (s % STATUS_LOG_INTERVAL_S == 0) {
            display_stats_t stats = {0};
            display_controller_get_stats(&stats);
            ESP_LOGI(TAG, "Up %lu s, level %s, displays %lu, free heap %lu (lowest %lu)",
                     (unsigned long)(esp_timer_get_time() / 1000000), fluid_level_to_string(fluid_sensors_get_level()),
                     (unsigned long)stats.total_displays, (unsigned long)esp_get_free_heap_size(),
                     (unsigned long)esp_get_minimum_free_heap_size());
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
