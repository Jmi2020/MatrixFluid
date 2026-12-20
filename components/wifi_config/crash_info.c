#include "crash_info.h"
#include "portal.h"

#include <stdlib.h>
#include <string.h>
#include "esp_attr.h"
#include "esp_core_dump.h"
#include "esp_log.h"
#include "esp_system.h"

static const char *TAG = "crash_info";
#define COUNT_MAGIC     0x4D464331
#define CRASH_LOOP_SIZE 4
#define SAFE_MODE_TRIES 2

// Kept across crashes and restarts, but not across power-off.
static RTC_NOINIT_ATTR uint32_t s_count_magic;
static RTC_NOINIT_ATTR uint32_t s_crashes_in_a_row;

static crash_info_t s_info = {.restart_reason = "Unknown"};

bool crash_info_count_restart(void) {
    if (s_count_magic != COUNT_MAGIC) {
        s_count_magic = COUNT_MAGIC;
        s_crashes_in_a_row = 0;
    }
    switch (esp_reset_reason()) {
        case ESP_RST_PANIC:
        case ESP_RST_INT_WDT:
        case ESP_RST_TASK_WDT:
        case ESP_RST_WDT:
            s_crashes_in_a_row++;
            break;
        case ESP_RST_BROWNOUT:
            break;  // A weak supply, for example while cranking, says nothing about the software
        default:
            s_crashes_in_a_row = 0;
            break;
    }
    return crash_info_is_crash_loop();
}

void crash_info_init(void) {
    switch (esp_reset_reason()) {
        case ESP_RST_POWERON:   s_info.restart_reason = "Power on"; break;
        case ESP_RST_SW:        s_info.restart_reason = "Requested restart"; break;
        case ESP_RST_USB:       s_info.restart_reason = "USB reset"; break;
        case ESP_RST_EXT:       s_info.restart_reason = "Reset pin"; break;
        case ESP_RST_PANIC:     s_info.restart_reason = "Software crash"; s_info.unexpected = true; break;
        case ESP_RST_INT_WDT:
        case ESP_RST_TASK_WDT:
        case ESP_RST_WDT:       s_info.restart_reason = "Software hang"; s_info.unexpected = true; break;
        case ESP_RST_BROWNOUT:  s_info.restart_reason = "Supply voltage dropped"; s_info.unexpected = true; break;
        default: break;
    }

    if (esp_core_dump_image_check() == ESP_OK) {
        s_info.has_crash = true;
        esp_core_dump_get_panic_reason(s_info.crash_reason, sizeof(s_info.crash_reason));
        esp_core_dump_summary_t *summary = malloc(sizeof(*summary));
        if (summary && esp_core_dump_get_summary(summary) == ESP_OK) {
            strlcpy(s_info.crash_task, summary->exc_task, sizeof(s_info.crash_task));
        }
        free(summary);
    }
    if (s_info.unexpected) {
        ESP_LOGE(TAG, "Last restart: %s%s%s %s", s_info.restart_reason,
                 s_info.has_crash ? ", crash record from task " : "", s_info.crash_task, s_info.crash_reason);
    } else {
        ESP_LOGI(TAG, "Last restart: %s", s_info.restart_reason);
    }
}

bool crash_info_is_crash_loop(void) {
    return s_crashes_in_a_row >= CRASH_LOOP_SIZE;
}

bool crash_info_safe_mode_crashes(void) {
    return s_crashes_in_a_row >= CRASH_LOOP_SIZE + SAFE_MODE_TRIES;
}

void crash_info_mark_stable(void) {
    s_crashes_in_a_row = 0;
}

const crash_info_t *crash_info_get(void) {
    return &s_info;
}

esp_err_t crash_info_clear(void) {
    const esp_err_t err = esp_core_dump_image_erase();
    if (err == ESP_OK) {
        s_info.has_crash = false;
        s_info.crash_task[0] = s_info.crash_reason[0] = '\0';
    }
    return err;
}
