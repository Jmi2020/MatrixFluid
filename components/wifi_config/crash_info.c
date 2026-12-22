#include "crash_info.h"
#include "portal.h"
#include "boot_plan.h"

#include <stdlib.h>
#include <string.h>
#include "esp_attr.h"
#include "esp_core_dump.h"
#include "esp_log.h"
#include "esp_system.h"

static const char *TAG = "crash_info";
// Changed whenever the record's layout changes (v1.0.0 used 0x4D464331). v1.0.0 does not write our
// magic number, so a rollback to it and back can leave its numbers in our record: those are refused
// by boot_record_usable().
#define RECORD_MAGIC 0x4D464332

// Kept across crashes and restarts, but not across power-off.
static RTC_NOINIT_ATTR uint32_t s_magic;
static RTC_NOINIT_ATTR boot_record_t s_record;

static crash_info_t s_info = {.restart_reason = "Unknown"};
static boot_mode_t s_mode;
static uint32_t s_left_out;  // Optional steps not started this time
static bool s_cleared;       // The crash record was erased since start-up

static restart_kind_t kind_of(esp_reset_reason_t reason) {
    switch (reason) {
        case ESP_RST_PANIC:
        case ESP_RST_INT_WDT:
        case ESP_RST_TASK_WDT:
        case ESP_RST_WDT:
            return RESTART_CRASH;
        case ESP_RST_BROWNOUT:
            return RESTART_POWER_DIP;  // A weak supply, for example while cranking, says nothing about the software
        default:
            return RESTART_OTHER;
    }
}

static void set_restart_reason(esp_reset_reason_t reason) {
    switch (reason) {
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
}

boot_mode_t crash_info_count_restart(void) {
    if (s_magic != RECORD_MAGIC || !boot_record_usable(&s_record)) {
        s_magic = RECORD_MAGIC;
        boot_stable(&s_record);
    }
    const esp_reset_reason_t reason = esp_reset_reason();
    boot_restarted(&s_record, kind_of(reason));
    set_restart_reason(reason);
    s_mode = boot_mode(&s_record);
    return s_mode;
}

boot_mode_t crash_info_mode(void) {
    return s_mode;
}

bool crash_info_step_begin(boot_step_t step) {
    if (boot_step_begin(&s_record, step)) {
        return true;
    }
    s_left_out |= step;
    ESP_LOGW(TAG, "Leaving out the %s: %s", boot_step_name(step),
             (s_record.blamed & step) ? "it crashed or hung while starting" : "already started once in last-resort mode");
    return false;
}

void crash_info_step_end(void) {
    boot_step_end(&s_record);
}

uint32_t crash_info_left_out(void) {
    return s_left_out;
}

uint32_t crash_info_crashed_steps(void) {
    return s_record.blamed;
}

bool crash_info_record_unreadable(void) {
    const uint32_t step = BOOT_STEP_CRASH_RECORD;
    return (s_left_out & step) && (s_record.blamed & step) && !s_cleared;
}

void crash_info_init(void) {
    if (s_info.unexpected) {
        ESP_LOGE(TAG, "Last restart: %s", s_info.restart_reason);
    } else {
        ESP_LOGI(TAG, "Last restart: %s", s_info.restart_reason);
    }
}

void crash_info_read_record(void) {
    if (esp_core_dump_image_check() != ESP_OK) {
        return;
    }
    s_info.has_crash = true;
    esp_core_dump_get_panic_reason(s_info.crash_reason, sizeof(s_info.crash_reason));
    esp_core_dump_summary_t *summary = malloc(sizeof(*summary));
    if (summary && esp_core_dump_get_summary(summary) == ESP_OK) {
        strlcpy(s_info.crash_task, summary->exc_task, sizeof(s_info.crash_task));
    }
    free(summary);
    ESP_LOGW(TAG, "Crash record stored, from task %s: %s", s_info.crash_task, s_info.crash_reason);
}

void crash_info_mark_stable(void) {
    boot_stable(&s_record);
}

const crash_info_t *crash_info_get(void) {
    return &s_info;
}

esp_err_t crash_info_clear(void) {
    const esp_err_t err = esp_core_dump_image_erase();
    if (err == ESP_OK) {
        s_cleared = true;
        s_info.has_crash = false;
        s_info.crash_task[0] = s_info.crash_reason[0] = '\0';
    }
    return err;
}
