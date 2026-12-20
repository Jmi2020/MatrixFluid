/**
 * @file fluid_sensors.c
 * @brief Reads the digital level sensors and reports filtered level changes
 */

#include "fluid_sensors.h"

#include <string.h>
#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "fluid_sensors";

#define TASK_STACK_BYTES   4096
#define TASK_PRIORITY      5
#define HEARTBEAT_LIMIT_MS 3000

static const gpio_num_t SENSOR_GPIO[FLUID_SENSOR_COUNT] = {
    FLUID_FULL_SENSOR_GPIO, FLUID_HALF_SENSOR_GPIO, FLUID_LOW_SENSOR_GPIO, FLUID_EMPTY_SENSOR_GPIO,
};

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static TaskHandle_t s_task;
static fluid_filter_t s_filter;  // Monitor task only, once it is running
static uint32_t s_interval_ms = FLUID_READ_INTERVAL_MS;

// Guarded by s_mux. Held for a few instructions only, so readers never time out.
static struct {
    bool initialized;
    fluid_level_t level;
    uint32_t error_count;
    uint32_t heartbeat_ms;
    fluid_level_callback_t callback;
    void *callback_ctx;
} s_shared = {.level = FLUID_LEVEL_SENSOR_ERROR};

static uint32_t now_ms(void) {
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static bool is_wet(int idx) {
    return (FLUID_SENSORS_INSTALLED & FLUID_BIT(idx)) && gpio_get_level(SENSOR_GPIO[idx]) != 0;
}

static fluid_level_t read_level(void) {
    bool wet[FLUID_SENSOR_COUNT];
    for (int i = 0; i < FLUID_SENSOR_COUNT; ++i) {
        wet[i] = is_wet(i);
    }
    return fluid_logic_level(wet, FLUID_SENSORS_INSTALLED);
}

static void monitor_task(void *arg) {
    (void)arg;
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_task_wdt_add(NULL));
    TickType_t wake = xTaskGetTickCount();

    while (1) {
        const uint32_t now = now_ms();
        const fluid_level_t old_level = s_filter.stable;
        const bool changed = fluid_filter_update(&s_filter, read_level(), now);
        const fluid_level_t level = s_filter.stable;

        portENTER_CRITICAL(&s_mux);
        s_shared.level = level;
        s_shared.heartbeat_ms = now ? now : 1;
        if (changed && level == FLUID_LEVEL_SENSOR_ERROR) {
            s_shared.error_count++;
        }
        const fluid_level_callback_t cb = s_shared.callback;
        void *ctx = s_shared.callback_ctx;
        portEXIT_CRITICAL(&s_mux);

        if (changed && cb) {
            cb(level, old_level, ctx);  // No lock held: the callback may log or read the level
        }
        esp_task_wdt_reset();
        vTaskDelayUntil(&wake, pdMS_TO_TICKS(s_interval_ms));
    }
}

esp_err_t fluid_sensors_init(const fluid_config_t *config) {
    if (s_task) {
        return ESP_OK;
    }
    if (config && config->read_interval_ms >= 10) {
        s_interval_ms = config->read_interval_ms;
    }

    uint64_t pins = 0;
    for (int i = 0; i < FLUID_SENSOR_COUNT; ++i) {
        if (FLUID_SENSORS_INSTALLED & FLUID_BIT(i)) {
            pins |= 1ULL << SENSOR_GPIO[i];
        }
    }
    const gpio_config_t io = {
        .pin_bit_mask = pins,
        .mode = GPIO_MODE_INPUT,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,  // A disconnected sensor reads dry, the cautious answer
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&io), TAG, "GPIO config failed");

    const fluid_level_t first = read_level();
    fluid_filter_init(&s_filter, first, now_ms(), FLUID_SETTLE_MS);
    portENTER_CRITICAL(&s_mux);
    s_shared.level = first;
    s_shared.initialized = true;
    portEXIT_CRITICAL(&s_mux);

    if (xTaskCreate(monitor_task, "fluid_monitor", TASK_STACK_BYTES, NULL, TASK_PRIORITY, &s_task) != pdPASS) {
        s_task = NULL;
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "Started, first reading: %s", fluid_level_to_string(first));
    return ESP_OK;
}

fluid_level_t fluid_sensors_get_level(void) {
    portENTER_CRITICAL(&s_mux);
    const fluid_level_t level = s_shared.level;
    portEXIT_CRITICAL(&s_mux);
    return level;
}

esp_err_t fluid_sensors_read_raw(fluid_reading_t *reading) {
    ESP_RETURN_ON_FALSE(reading, ESP_ERR_INVALID_ARG, TAG, "reading is NULL");
    memset(reading, 0, sizeof(*reading));
    if (!s_shared.initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    reading->full_sensor_signal_high = reading->full_sensor_submerged = is_wet(FLUID_IDX_FULL);
    reading->half_sensor_signal_high = reading->half_sensor_submerged = is_wet(FLUID_IDX_HALF);
    reading->low_sensor_signal_high = reading->low_sensor_submerged = is_wet(FLUID_IDX_LOW);
    reading->empty_sensor_signal_high = reading->empty_sensor_submerged = is_wet(FLUID_IDX_RESERVE);
    reading->timestamp_ms = now_ms();
    reading->is_valid = true;
    return ESP_OK;
}

esp_err_t fluid_sensors_register_callback(fluid_level_callback_t callback, void *user_ctx) {
    portENTER_CRITICAL(&s_mux);
    s_shared.callback = callback;
    s_shared.callback_ctx = user_ctx;
    portEXIT_CRITICAL(&s_mux);
    return ESP_OK;
}

uint32_t fluid_sensors_get_error_count(void) {
    portENTER_CRITICAL(&s_mux);
    const uint32_t n = s_shared.error_count;
    portEXIT_CRITICAL(&s_mux);
    return n;
}

bool fluid_sensors_is_healthy(void) {
    portENTER_CRITICAL(&s_mux);
    const uint32_t beat = s_shared.heartbeat_ms;
    portEXIT_CRITICAL(&s_mux);
    return beat && (uint32_t)(now_ms() - beat) < HEARTBEAT_LIMIT_MS;
}

const char *fluid_level_to_string(fluid_level_t level) {
    switch (level) {
        case FLUID_LEVEL_FULL:         return "FULL";
        case FLUID_LEVEL_ABOVE_HALF:   return "ABOVE_HALF";
        case FLUID_LEVEL_BELOW_HALF:   return "BELOW_HALF";
        case FLUID_LEVEL_NEAR_EMPTY:   return "NEAR_EMPTY";
        case FLUID_LEVEL_EMPTY:        return "EMPTY";
        case FLUID_LEVEL_SENSOR_ERROR: return "SENSOR_ERROR";
        default:                       return "UNKNOWN";
    }
}
