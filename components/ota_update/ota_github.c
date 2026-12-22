#include "ota_github.h"

#include <stdio.h>
#include <string.h>
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_https_ota.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "ota_internal.h"
#include "ota_update.h"
#include "version_cmp.h"

static const char *TAG = "ota_github";

#ifndef OTA_GITHUB_URL
#define OTA_GITHUB_URL "https://github.com/Jmi2020/MatrixFluid/releases/latest/download/MatrixFluid.bin"
#endif
#define TASK_STACK_BYTES 8192  // TLS handshakes need most of this
#define CONNECT_LIMIT_US (120 * 1000000LL)
#define STALL_LIMIT_US   (60 * 1000000LL)
#define TOTAL_LIMIT_US   (600 * 1000000LL)

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static ota_github_status_t s_status;  // Guarded by s_mux
static int s_http_status;             // Update task only

static void set_state(ota_github_state_t state, const char *release, const char *error) {
    portENTER_CRITICAL(&s_mux);
    s_status.state = state;
    if (release) {
        strlcpy(s_status.release, release, sizeof(s_status.release));
    }
    strlcpy(s_status.error, error ? error : "", sizeof(s_status.error));
    portEXIT_CRITICAL(&s_mux);
    if (error) {
        ESP_LOGW(TAG, "%s", error);
    }
}

static void set_percent(int percent) {
    portENTER_CRITICAL(&s_mux);
    s_status.percent = percent;
    portEXIT_CRITICAL(&s_mux);
}

void ota_github_get_status(ota_github_status_t *out) {
    portENTER_CRITICAL(&s_mux);
    *out = s_status;
    portEXIT_CRITICAL(&s_mux);
}

const char *ota_github_state_name(ota_github_state_t state) {
    static const char *const NAMES[] = {"idle", "checking", "up_to_date", "available", "installing", "restarting", "failed"};
    return state <= OTA_GITHUB_FAILED ? NAMES[state] : "idle";
}

static esp_err_t on_http(esp_http_client_event_t *event) {
    // The code is only set once all headers have arrived, so the last event with a valid one counts.
    const int status = esp_http_client_get_status_code(event->client);
    if (status > 0) {
        s_http_status = status;
    }
    return ESP_OK;
}

static esp_timer_handle_t s_deadline;  // Only one check or install runs at a time
static bool s_installing;

static void on_connect_deadline(void *arg) {
    (void)arg;
    if (!s_installing && ota_update_busy()) {
        esp_timer_start_once(s_deadline, 30 * 1000000LL);  // Someone is uploading a file meanwhile: let it finish
        return;
    }
    ESP_LOGE(TAG, "GitHub stopped answering. Restarting with the unchanged firmware");
    esp_restart();
}

static void log_stack_left(void) {
    ESP_LOGI(TAG, "Least stack left: %u bytes", (unsigned)uxTaskGetStackHighWaterMark(NULL));
}

/** Connect and read only the image header. Returns NULL on success, else a message. */
static const char *connect_release(esp_https_ota_handle_t *handle, esp_app_desc_t *app) {
    const esp_http_client_config_t http = {
        .url = OTA_GITHUB_URL,
        .timeout_ms = 15000,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .event_handler = on_http,
        .buffer_size = 4096,     // GitHub answers with ~6 KB of headers
        .buffer_size_tx = 2048,  // and redirects to an address of ~1 KB
        .keep_alive_enable = true,
    };
    const esp_https_ota_config_t config = {.http_config = &http};

    *handle = NULL;
    s_http_status = 0;
    if (esp_https_ota_begin(&config, handle) != ESP_OK) {
        return s_http_status == 404 ? "No release has been published on GitHub yet"
             : s_http_status        ? "GitHub did not deliver the firmware"
                                    : "GitHub could not be reached. Check the home Wi-Fi connection";
    }
    if (esp_https_ota_get_img_desc(*handle, app) != ESP_OK) {
        return "The release does not contain a valid firmware file";
    }
    return ota_reject_app(app);
}

/**
 * esp_https_ota retries a silent connection for ever while it reads the header, and offers no way to
 * stop it. Nothing has been written at that point, so a restart is a safe way out.
 */
static const char *open_release(esp_https_ota_handle_t *handle, esp_app_desc_t *app, bool installing) {
    const esp_timer_create_args_t args = {.callback = on_connect_deadline, .name = "ota_connect"};
    *handle = NULL;
    s_installing = installing;
    if (esp_timer_create(&args, &s_deadline) != ESP_OK) {
        return "Not enough memory";
    }
    esp_timer_start_once(s_deadline, CONNECT_LIMIT_US);
    const char *problem = connect_release(handle, app);
    esp_timer_stop(s_deadline);
    while (esp_timer_delete(s_deadline) == ESP_ERR_INVALID_STATE) {
        esp_timer_stop(s_deadline);  // The callback armed it again in between
    }
    return problem;
}

static void check_task(void *arg) {
    (void)arg;
    esp_https_ota_handle_t handle;
    esp_app_desc_t app;
    const char *problem = open_release(&handle, &app, false);
    if (handle) {
        esp_https_ota_abort(handle);  // Nothing has been written to flash at this point
    }
    if (problem) {
        set_state(OTA_GITHUB_FAILED, NULL, problem);
    } else if (version_is_newer(app.version, esp_app_get_description()->version)) {
        set_state(OTA_GITHUB_AVAILABLE, app.version, NULL);
    } else {
        set_state(OTA_GITHUB_UP_TO_DATE, app.version, NULL);
    }
    log_stack_left();
    vTaskDelete(NULL);
}

static const char *install(bool *changed) {
    esp_https_ota_handle_t handle;
    esp_app_desc_t app;
    const char *problem = open_release(&handle, &app, true);
    ota_github_status_t shown;
    ota_github_get_status(&shown);
    if (!problem && strcmp(app.version, shown.release) != 0 && version_is_newer(app.version, esp_app_get_description()->version)) {
        // A newer release was published after the check. Ask again instead of installing something else.
        esp_https_ota_abort(handle);
        set_state(OTA_GITHUB_AVAILABLE, app.version, NULL);
        *changed = true;
        return NULL;
    }
    if (!problem && !version_is_newer(app.version, esp_app_get_description()->version)) {
        problem = "The newest release is not newer than the running version";
    }
    if (problem) {
        if (handle) {
            esp_https_ota_abort(handle);
        }
        return problem;
    }

    set_state(OTA_GITHUB_INSTALLING, app.version, NULL);
    const int size = esp_https_ota_get_image_size(handle);
    const int64_t started = esp_timer_get_time();
    int64_t last_progress = started;
    int received = 0;
    esp_err_t err;
    while ((err = esp_https_ota_perform(handle)) == ESP_ERR_HTTPS_OTA_IN_PROGRESS) {
        const int64_t now = esp_timer_get_time();
        const int total = esp_https_ota_get_image_len_read(handle);
        if (total > received) {
            received = total;
            last_progress = now;
            if (size > 0) {
                set_percent((int)(100LL * received / size));
            }
        } else if (now - last_progress > STALL_LIMIT_US) {
            break;
        }
        if (now - started > TOTAL_LIMIT_US) {
            break;
        }
    }
    if (err != ESP_OK || !esp_https_ota_is_complete_data_received(handle)) {
        esp_https_ota_abort(handle);
        return "The download was interrupted. The current firmware is unchanged";
    }
    // Verifies the checksum and selects the new image. The rollback gate confirms it after the restart.
    if (esp_https_ota_finish(handle) != ESP_OK) {
        return "The download is damaged. The current firmware is unchanged";
    }
    return NULL;
}

static void install_task(void *arg) {
    (void)arg;
    bool changed = false;
    const char *problem = install(&changed);
    log_stack_left();
    if (changed) {
        ota_release(NULL);
    } else if (problem) {
        set_state(OTA_GITHUB_FAILED, NULL, problem);
        ota_release(problem);
    } else {
        set_state(OTA_GITHUB_RESTARTING, NULL, NULL);
        ESP_LOGW(TAG, "Update installed. Restarting");
        ota_restart_soon();
    }
    vTaskDelete(NULL);
}

/** Move to `next` unless a check or install is already running. */
static bool enter(ota_github_state_t next, bool need_available) {
    portENTER_CRITICAL(&s_mux);
    const ota_github_state_t now = s_status.state;
    const bool idle = now != OTA_GITHUB_CHECKING && now != OTA_GITHUB_INSTALLING && now != OTA_GITHUB_RESTARTING;
    const bool ok = idle && (!need_available || now == OTA_GITHUB_AVAILABLE);
    if (ok) {
        s_status.state = next;
        s_status.percent = 0;
        s_status.error[0] = '\0';
    }
    portEXIT_CRITICAL(&s_mux);
    return ok;
}

esp_err_t ota_github_check(void) {
    if (!enter(OTA_GITHUB_CHECKING, false)) {
        return ESP_ERR_INVALID_STATE;
    }
    if (xTaskCreate(check_task, "ota_check", TASK_STACK_BYTES, NULL, 3, NULL) != pdPASS) {
        set_state(OTA_GITHUB_FAILED, NULL, "Not enough memory");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t ota_github_install(void) {
    if (ota_is_confirming() || !enter(OTA_GITHUB_INSTALLING, true)) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!ota_claim()) {
        set_state(OTA_GITHUB_AVAILABLE, NULL, NULL);
        return ESP_ERR_INVALID_STATE;
    }
    if (xTaskCreate(install_task, "ota_install", TASK_STACK_BYTES, NULL, 3, NULL) != pdPASS) {
        set_state(OTA_GITHUB_FAILED, NULL, "Not enough memory");
        ota_release("Not enough memory");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
