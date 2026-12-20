#include "ota_update.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "ota_internal.h"

static const char *TAG = "ota_update";

#define CHUNK_BYTES          4096
#define MAX_STALLS           6     // Consecutive receive timeouts (5 s each) before giving up
#define MAX_DISCARD_BYTES    (4 * 1024 * 1024)
#define HEALTHY_SECONDS      60    // Long enough for home Wi-Fi, messages and alerts to have run
#define UPLOAD_LIMIT_MS      (10 * 60 * 1000)
#define APP_DESC_OFFSET      (sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t))
#define HEADER_BYTES         (APP_DESC_OFFSET + sizeof(esp_app_desc_t))

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static bool s_busy;
static char s_last_error[96];
static ota_health_check_t s_check;
static unsigned s_timeout_s;
static char s_rolled_back[32];  // Looked up once: the check reads a whole image from flash

bool ota_claim(void) {
    portENTER_CRITICAL(&s_mux);
    const bool ok = !s_busy;
    s_busy = true;
    portEXIT_CRITICAL(&s_mux);
    return ok;
}

void ota_release(const char *error) {
    portENTER_CRITICAL(&s_mux);
    strlcpy(s_last_error, error ? error : "", sizeof(s_last_error));
    s_busy = false;
    portEXIT_CRITICAL(&s_mux);
}

bool ota_update_busy(void) {
    portENTER_CRITICAL(&s_mux);
    const bool busy = s_busy;
    portEXIT_CRITICAL(&s_mux);
    return busy;
}

bool ota_is_confirming(void) {
    esp_ota_img_states_t state;
    return esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) == ESP_OK &&
           state == ESP_OTA_IMG_PENDING_VERIFY;
}

void ota_update_get_status(ota_status_t *out) {
    memset(out, 0, sizeof(*out));
    const esp_app_desc_t *app = esp_app_get_description();
    strlcpy(out->version, app->version, sizeof(out->version));
    snprintf(out->built, sizeof(out->built), "%s %.8s", app->date, app->time);
    strlcpy(out->slot, esp_ota_get_running_partition()->label, sizeof(out->slot));
    out->confirming = ota_is_confirming();

    strlcpy(out->rolled_back, s_rolled_back, sizeof(out->rolled_back));

    portENTER_CRITICAL(&s_mux);
    out->busy = s_busy;
    strlcpy(out->last_error, s_last_error, sizeof(out->last_error));
    portEXIT_CRITICAL(&s_mux);
}

// ---------------------------------------------------------------------------
// Rollback gate
// ---------------------------------------------------------------------------

static void gate_task(void *arg) {
    (void)arg;
    unsigned healthy = 0;
    for (unsigned s = 0; s < s_timeout_s && healthy < HEALTHY_SECONDS; ++s) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        healthy = s_check() ? healthy + 1 : 0;
    }
    if (healthy >= HEALTHY_SECONDS && esp_ota_mark_app_valid_cancel_rollback() == ESP_OK) {
        ESP_LOGI(TAG, "New firmware confirmed");
    } else {
        ESP_LOGE(TAG, "New firmware is not healthy. Returning to the previous version");
        vTaskDelay(pdMS_TO_TICKS(200));
        esp_ota_mark_app_invalid_rollback_and_reboot();
        // Only reached if there is nothing to go back to. Keep running what we have.
        ESP_LOGE(TAG, "Rollback was not possible");
    }
    vTaskDelete(NULL);
}

esp_err_t ota_update_start_gate(ota_health_check_t check, unsigned timeout_s) {
    if (!check) {
        return ESP_ERR_INVALID_ARG;
    }
    const esp_partition_t *bad = esp_ota_get_last_invalid_partition();
    esp_app_desc_t bad_app;
    if (bad && esp_ota_get_partition_description(bad, &bad_app) == ESP_OK) {
        strlcpy(s_rolled_back, bad_app.version, sizeof(s_rolled_back));
    }
    if (!ota_is_confirming()) {
        return ESP_OK;
    }
    ESP_LOGW(TAG, "First start of new firmware: confirming within %u s", timeout_s);
    s_check = check;
    s_timeout_s = timeout_s;
    return xTaskCreate(gate_task, "ota_gate", 4096, NULL, 6, NULL) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

// ---------------------------------------------------------------------------
// Upload
// ---------------------------------------------------------------------------

const char *ota_reject_app(const esp_app_desc_t *app) {
    if (app->magic_word != ESP_APP_DESC_MAGIC_WORD) {
        return "This is not an ESP32 application file";
    }
    if (strncmp(app->project_name, esp_app_get_description()->project_name, sizeof(app->project_name)) != 0) {
        return "This firmware is for a different project";
    }
    return NULL;
}

/** Returns NULL if the first bytes belong to a MatrixFluid image for this chip, else the reason. */
static const char *reject_reason(const uint8_t *head) {
    esp_image_header_t image;
    esp_app_desc_t app;
    memcpy(&image, head, sizeof(image));
    memcpy(&app, head + APP_DESC_OFFSET, sizeof(app));

    if (image.magic != ESP_IMAGE_HEADER_MAGIC || app.magic_word != ESP_APP_DESC_MAGIC_WORD) {
        return "This is not an ESP32 application file";
    }
    if (image.chip_id != CONFIG_IDF_FIRMWARE_CHIP_ID) {
        return "This firmware is for a different chip";
    }
    return ota_reject_app(&app);
}

/** Fill buf completely. Returns false if the connection closed or stalled, or the deadline passed. */
static bool receive_exact(httpd_req_t *req, uint8_t *buf, size_t len, int64_t deadline_us) {
    int stalls = 0;
    for (size_t got = 0; got < len;) {
        if (esp_timer_get_time() > deadline_us) {
            return false;
        }
        const int n = httpd_req_recv(req, (char *)buf + got, len - got);
        if (n > 0) {
            got += (size_t)n;
            stalls = 0;
        } else if (n != HTTPD_SOCK_ERR_TIMEOUT || ++stalls >= MAX_STALLS) {
            return false;
        }
    }
    return true;
}

static void restart_task(void *arg) {
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(1500));  // Let the HTTP reply reach the browser
    esp_restart();
}

void ota_restart_soon(void) {
    if (xTaskCreate(restart_task, "ota_restart", 3072, NULL, 6, NULL) != pdPASS) {
        esp_restart();
    }
}

/**
 * Send an error, then read and discard the rest of the upload. Closing the connection with data
 * unread would reset it, and the browser would show a network error instead of the reason.
 */
static esp_err_t refuse(httpd_req_t *req, const char *status, const char *message) {
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_sendstr(req, message);

    char scrap[512];
    for (size_t total = 0; total < MAX_DISCARD_BYTES;) {
        const int n = httpd_req_recv(req, scrap, sizeof(scrap));
        if (n == 0) {
            return ESP_OK;
        }
        if (n < 0) {
            break;
        }
        total += (size_t)n;
    }
    return ESP_FAIL;
}

static esp_err_t fail(httpd_req_t *req, const char *status, const char *message) {
    ESP_LOGE(TAG, "Update refused: %s", message);
    ota_release(message);
    return refuse(req, status, message);
}

esp_err_t ota_update_http_handler(httpd_req_t *req) {
    if (!ota_claim()) {
        return refuse(req, "409 Conflict", "An update is already running");
    }
    if (ota_is_confirming()) {
        // Do not read the rest: that would keep the web server busy and could fail its own health check.
        ota_release(NULL);
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_sendstr(req, "The current firmware is still being checked. Try again in a minute");
        return ESP_FAIL;
    }

    const esp_partition_t *slot = esp_ota_get_next_update_partition(NULL);
    if (!slot) {
        return fail(req, "500 Internal Server Error", "No update slot in the flash layout");
    }
    if (req->content_len < HEADER_BYTES || req->content_len > slot->size) {
        return fail(req, "400 Bad Request", "The file size is not valid for this device");
    }

    uint8_t *buf = malloc(CHUNK_BYTES);
    if (!buf) {
        return fail(req, "503 Service Unavailable", "Not enough memory. Restart the device and try again");
    }

    // Check the header before touching flash.
    size_t have = req->content_len < CHUNK_BYTES ? req->content_len : CHUNK_BYTES;
    const int64_t deadline_us = esp_timer_get_time() + UPLOAD_LIMIT_MS * 1000LL;
    if (!receive_exact(req, buf, have, deadline_us)) {
        free(buf);
        return fail(req, "408 Request Timeout", "The upload stopped");
    }
    const char *reason = reject_reason(buf);
    if (reason) {
        free(buf);
        return fail(req, "400 Bad Request", reason);
    }

    esp_ota_handle_t handle = 0;
    esp_err_t err = esp_ota_begin(slot, OTA_WITH_SEQUENTIAL_WRITES, &handle);
    if (err != ESP_OK) {
        free(buf);
        return fail(req, "500 Internal Server Error", esp_err_to_name(err));
    }
    ESP_LOGI(TAG, "Writing %u bytes to %s", (unsigned)req->content_len, slot->label);

    size_t left = req->content_len;
    const char *problem = NULL;
    while (1) {
        err = esp_ota_write(handle, buf, have);
        if (err != ESP_OK) {
            problem = "Writing to flash failed";
            break;
        }
        left -= have;
        if (left == 0) {
            break;
        }
        have = left < CHUNK_BYTES ? left : CHUNK_BYTES;
        if (!receive_exact(req, buf, have, deadline_us)) {
            problem = "The upload stopped. The current firmware is unchanged";
            break;
        }
    }
    free(buf);
    if (problem) {
        esp_ota_abort(handle);
        return fail(req, "500 Internal Server Error", problem);
    }

    err = esp_ota_end(handle);  // Verifies the image checksum
    if (err != ESP_OK) {
        return fail(req, "400 Bad Request", "The file is damaged. The current firmware is unchanged");
    }
    err = esp_ota_set_boot_partition(slot);
    if (err != ESP_OK) {
        return fail(req, "500 Internal Server Error", "The new firmware could not be activated");
    }

    ESP_LOGW(TAG, "Update installed in %s. Restarting", slot->label);
    httpd_resp_sendstr(req, "Installed. Restarting now");
    ota_restart_soon();
    return ESP_OK;  // s_busy stays set until the restart
}
